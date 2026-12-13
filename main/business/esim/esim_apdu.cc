#include "business/esim/esim_apdu.h"

#include <algorithm>

namespace esim {

static constexpr size_t kMaxResponseBytes = 16 * 1024;  // 续取总量上限，防止异常卡无限 61xx
static constexpr int kMaxGetResponse = 96;

bool ApduChannel::Open(const Bytes& aid) {
    Close();
    error_ = ApduError::None;
    cme_ = -1;
    sw_ = 0;
    int channel = -1;
    switch (uicc::OpenLogicalChannel(port_, aid, kOpenTimeoutMs, channel, cme_)) {
        case uicc::AtResult::Ok:
            channel_ = channel;
            return true;
        case uicc::AtResult::AtFailed:
            error_ = ApduError::AtFailed;
            return false;
        case uicc::AtResult::BadArgument:
            error_ = ApduError::TooLong;
            return false;
        default:
            error_ = ApduError::BadResponse;
            return false;
    }
}

bool ApduChannel::Close() {
    if (channel_ < 0) {
        return true;
    }
    const int channel = channel_;
    channel_ = -1;  // 无论成败都不再重复关闭，避免误关其他模块后来打开的同号通道
    return uicc::CloseLogicalChannel(port_, channel, 5000);
}

bool ApduChannel::Send(const Bytes& apdu, Bytes& raw) {
    if (channel_ < 0) {
        error_ = ApduError::NotOpen;
        return false;
    }
    switch (uicc::TransmitLogical(port_, channel_, apdu, kApduTimeoutMs, raw, cme_)) {
        case uicc::AtResult::Ok:
            return true;
        case uicc::AtResult::AtFailed:
            error_ = ApduError::AtFailed;
            return false;
        case uicc::AtResult::BadArgument:
            error_ = ApduError::TooLong;
            return false;
        default:
            error_ = ApduError::BadResponse;
            return false;
    }
}

bool ApduChannel::Transmit(const Bytes& apdu, Bytes& data, uint16_t& sw) {
    error_ = ApduError::None;
    cme_ = -1;
    data.clear();
    if (apdu.size() < 4) {
        error_ = ApduError::TooLong;
        return false;
    }
    Bytes command = apdu;
    command[0] = ClaWithChannel(command[0], channel_);
    Bytes raw;
    if (!Send(command, raw)) {
        return false;
    }
    if (raw.size() == 2 && raw[0] == 0x6C) {
        // 6Cxx：Le 不对，按卡给出的长度重发同一条命令
        const uint8_t le = raw[1];
        Bytes retry = command;
        if (retry.size() == 4) {
            retry.push_back(le);
        } else {
            const size_t lc = retry[4];
            if (retry.size() == 5) {
                retry[4] = le;  // 情形 2：第 5 字节即 Le
            } else if (retry.size() == 5 + lc) {
                retry.push_back(le);  // 情形 3 补 Le
            } else {
                retry.back() = le;  // 情形 4 替换 Le
            }
        }
        if (!Send(retry, raw)) {
            return false;
        }
    }
    for (int round = 0;; ++round) {
        const uint8_t sw1 = raw[raw.size() - 2];
        const uint8_t sw2 = raw[raw.size() - 1];
        data.insert(data.end(), raw.begin(), raw.end() - 2);
        if (data.size() > kMaxResponseBytes) {
            error_ = ApduError::BadResponse;
            return false;
        }
        if (sw1 == 0x61 && round < kMaxGetResponse) {
            // 61xx：还有 xx 字节（00 表示 256）待取，用 GET RESPONSE 续取
            const Bytes get = {ClaWithChannel(0x00, channel_), 0xC0, 0x00, 0x00, sw2};
            if (!Send(get, raw)) {
                return false;
            }
            continue;
        }
        sw = static_cast<uint16_t>((sw1 << 8) | sw2);
        sw_ = sw;
        return true;
    }
}

bool ApduChannel::StoreData(const Bytes& request, Bytes& response) {
    response.clear();
    if (request.empty()) {
        error_ = ApduError::TooLong;
        return false;
    }
    const size_t blocks = (request.size() + kStoreDataChunk - 1) / kStoreDataChunk;
    if (blocks > 256) {
        error_ = ApduError::TooLong;
        return false;
    }
    for (size_t i = 0; i < blocks; ++i) {
        const size_t offset = i * kStoreDataChunk;
        const size_t length = std::min(kStoreDataChunk, request.size() - offset);
        const bool last = i + 1 == blocks;
        Bytes apdu = {0x80, 0xE2, static_cast<uint8_t>(last ? 0x91 : 0x11), static_cast<uint8_t>(i),
                      static_cast<uint8_t>(length)};
        apdu.insert(apdu.end(), request.begin() + offset, request.begin() + offset + length);
        Bytes data;
        uint16_t sw = 0;
        if (!Transmit(apdu, data, sw)) {
            return false;
        }
        if (sw != 0x9000) {
            error_ = ApduError::Status;
            return false;
        }
        if (last) {
            response.swap(data);
        }
    }
    return true;
}

}  // namespace esim
