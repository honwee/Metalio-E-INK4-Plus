#include "business/esim/esim_apdu.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace esim {

static constexpr size_t kMaxResponseBytes = 16 * 1024;  // 续取总量上限，防止异常卡无限 61xx
static constexpr int kMaxGetResponse = 96;

int ParseCmeError(const std::string& response) {
    const size_t pos = response.find("+CME ERROR:");
    if (pos == std::string::npos) {
        return -1;
    }
    size_t p = pos + 11;
    while (p < response.size() && response[p] == ' ') {
        ++p;
    }
    if (p >= response.size() || !std::isdigit(static_cast<unsigned char>(response[p]))) {
        return -1;
    }
    return std::atoi(response.c_str() + p);
}

int ParseCcho(const std::string& response) {
    size_t pos = response.find("+CCHO:");
    if (pos != std::string::npos) {
        pos += 6;
        while (pos < response.size() && response[pos] == ' ') {
            ++pos;
        }
        if (pos < response.size() && std::isdigit(static_cast<unsigned char>(response[pos]))) {
            return std::atoi(response.c_str() + pos);
        }
        return -1;
    }
    // 部分模组只回一行数字（3GPP 27.007 允许省略前缀）
    size_t start = 0;
    while (start < response.size()) {
        size_t end = response.find('\n', start);
        if (end == std::string::npos) {
            end = response.size();
        }
        std::string line = response.substr(start, end - start);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        size_t lead = 0;
        while (lead < line.size() && line[lead] == ' ') {
            ++lead;
        }
        line.erase(0, lead);
        if (!line.empty() && line.size() <= 3) {
            bool digits = true;
            for (char c : line) {
                digits = digits && std::isdigit(static_cast<unsigned char>(c));
            }
            if (digits) {
                return std::atoi(line.c_str());
            }
        }
        start = end + 1;
    }
    return -1;
}

bool ParseCgla(const std::string& response, Bytes& out) {
    size_t p = response.find("+CGLA:");
    if (p == std::string::npos) {
        return false;
    }
    p += 6;
    while (p < response.size() && response[p] == ' ') {
        ++p;
    }
    size_t digits = 0;
    while (p < response.size() && std::isdigit(static_cast<unsigned char>(response[p]))) {
        ++p;
        ++digits;
    }
    if (digits == 0) {
        return false;
    }
    while (p < response.size() && response[p] == ' ') {
        ++p;
    }
    if (p >= response.size() || response[p] != ',') {
        return false;
    }
    ++p;
    while (p < response.size() && response[p] == ' ') {
        ++p;
    }
    if (p < response.size() && response[p] == '"') {
        ++p;
    }
    const size_t start = p;
    while (p < response.size() && std::isxdigit(static_cast<unsigned char>(response[p]))) {
        ++p;
    }
    Bytes bytes;
    if (!HexDecode(response.substr(start, p - start), bytes) || bytes.size() < 2) {
        return false;
    }
    out.swap(bytes);
    return true;
}

uint8_t ClaWithChannel(uint8_t cla, int channel) {
    if (channel < 0) {
        return cla;
    }
    if (channel < 4) {
        return static_cast<uint8_t>((cla & 0x9C) | channel);
    }
    if (channel < 20) {
        return static_cast<uint8_t>((cla & 0xB0) | 0x40 | (channel - 4));
    }
    return cla;
}

bool ApduChannel::Open(const Bytes& aid) {
    Close();
    error_ = ApduError::None;
    cme_ = -1;
    sw_ = 0;
    if (aid.empty() || aid.size() > 16) {
        error_ = ApduError::TooLong;
        return false;
    }
    std::string response;
    const std::string command = "AT+CCHO=\"" + HexEncode(aid) + "\"";
    if (!port_.Exec(command, response, kOpenTimeoutMs)) {
        error_ = ApduError::AtFailed;
        cme_ = ParseCmeError(response);
        return false;
    }
    const int channel = ParseCcho(response);
    if (channel < 1 || channel > 19) {
        error_ = ApduError::BadResponse;
        return false;
    }
    channel_ = channel;
    return true;
}

bool ApduChannel::Close() {
    if (channel_ < 0) {
        return true;
    }
    char command[24];
    std::snprintf(command, sizeof(command), "AT+CCHC=%d", channel_);
    channel_ = -1;  // 无论成败都不再重复关闭，避免误关其他模块后来打开的同号通道
    std::string response;
    return port_.Exec(command, response, 5000);
}

bool ApduChannel::Send(const Bytes& apdu, Bytes& raw) {
    if (channel_ < 0) {
        error_ = ApduError::NotOpen;
        return false;
    }
    if (apdu.size() < 4 || apdu.size() > 261) {
        error_ = ApduError::TooLong;
        return false;
    }
    const std::string hex = HexEncode(apdu);
    std::string command;
    command.reserve(hex.size() + 24);
    char head[32];
    std::snprintf(head, sizeof(head), "AT+CGLA=%d,%u,\"", channel_, static_cast<unsigned>(hex.size()));
    command.append(head).append(hex).append("\"");
    std::string response;
    if (!port_.Exec(command, response, kApduTimeoutMs)) {
        error_ = ApduError::AtFailed;
        cme_ = ParseCmeError(response);
        return false;
    }
    if (!ParseCgla(response, raw)) {
        error_ = ApduError::BadResponse;
        return false;
    }
    return true;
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
