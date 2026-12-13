#include "business/esim/esim_euicc.h"

namespace esim {

// AID 取自 GSMA SGP.02/SGP.22 与各厂商公开值（与 DJOneHub 的探测列表一致）
static const IsdrAid kAids[] = {
    {"eSTK.me SE0", "SE0", {0xA0, 0x65, 0x73, 0x74, 0x6B, 0x6D, 0x65, 0xFF, 0xFF, 0x49, 0x53, 0x44, 0x2D, 0x52, 0x20, 0x30}, true},
    {"eSTK.me SE1", "SE1", {0xA0, 0x65, 0x73, 0x74, 0x6B, 0x6D, 0x65, 0xFF, 0xFF, 0x49, 0x53, 0x44, 0x2D, 0x52, 0x20, 0x31}, true},
    {"GSMA ISD-R", "GSMA", {0xA0, 0x00, 0x00, 0x05, 0x59, 0x10, 0x10, 0xFF, 0xFF, 0xFF, 0xFF, 0x89, 0x00, 0x00, 0x01, 0x00}, false},
    {"eSIM.me", "eSIM.me", {0xA0, 0x00, 0x00, 0x05, 0x59, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x89, 0x00, 0x00, 0x03, 0x00}, false},
    {"eSIM.me V2", "eSIM.me", {0xA0, 0x00, 0x00, 0x05, 0x59, 0x10, 0x10, 0x00, 0x00, 0x00, 0x89, 0x00, 0x00, 0x00, 0x03, 0x00}, false},
    {"5ber.eSIM", "5ber", {0xA0, 0x00, 0x00, 0x05, 0x59, 0x10, 0x10, 0xFF, 0xFF, 0xFF, 0xFF, 0x89, 0x00, 0x05, 0x05, 0x00}, false},
    {"XeSIM", "XeSIM", {0xA0, 0x00, 0x00, 0x05, 0x59, 0x10, 0x10, 0xFF, 0xFF, 0xFF, 0xFF, 0x89, 0x00, 0x00, 0x01, 0x77}, false},
    {"LinksField", "LinksField", {0xA0, 0x00, 0x00, 0x05, 0x59, 0x10, 0x4C, 0x69, 0x6E, 0x6B, 0x73, 0x66, 0x69, 0x65, 0x6C, 0x64}, false},
    {"GlocalMe", "GlocalMe", {0xA0, 0x00, 0x00, 0x06, 0x28, 0x10, 0x10, 0xFF, 0xFF, 0xFF, 0xFF, 0x89, 0x00, 0x00, 0x01, 0x00}, false},
    {"eSTK.me AUX", "AUX", {0xA0, 0x65, 0x73, 0x74, 0x6B, 0x6D, 0x65, 0xFF, 0xFF, 0xFF, 0xFF, 0x49, 0x53, 0x44, 0x2D, 0x52}, true},
};

// eSTK.me 产品信息 AID：00 00 P1 00 00 读取，P1=03 产品名、02 固件、01 引导程序（00 为序列号，不读）
static const uint8_t kEstkProductAid[] = {0xA0, 0x65, 0x73, 0x74, 0x6B, 0x6D, 0x65, 0xFF,
                                          0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x6D, 0x67, 0x74};
// USIM 应用的 RID + 应用码（部分 AID），只用于区分「不是 eUICC」与「模组拒绝逻辑通道」
static const uint8_t kUsimPartialAid[] = {0xA0, 0x00, 0x00, 0x00, 0x87, 0x10, 0x02};

const IsdrAid* IsdrAidTable(size_t& count) {
    count = sizeof(kAids) / sizeof(kAids[0]);
    return kAids;
}

bool OpenIsdr(ApduChannel& channel, int aid_index) {
    size_t count = 0;
    const IsdrAid* table = IsdrAidTable(count);
    if (aid_index < 0 || static_cast<size_t>(aid_index) >= count) {
        return false;
    }
    return channel.Open(Bytes(table[aid_index].aid, table[aid_index].aid + 16));
}

bool Es10Call(ApduChannel& channel, const Bytes& request, Bytes& response) {
    return channel.StoreData(request, response);
}

int ReadProfiles(ApduChannel& channel, std::vector<ProfileInfo>& profiles) {
    Bytes response;
    if (!Es10Call(channel, Es10GetProfilesInfoRequest(), response)) {
        profiles.clear();
        return -1;
    }
    return Es10ParseProfilesInfo(response, profiles);
}

bool ReadDomain(ApduChannel& channel, Domain& domain) {
    Bytes response;
    if (!Es10Call(channel, Es10GetEidRequest(), response) || !Es10ParseEid(response, domain.eid)) {
        return false;
    }
    if (Es10Call(channel, Es10GetEuiccInfo2Request(), response)) {
        Es10ParseEuiccInfo2(response, domain.info);
    }
    if (domain.info.svn.empty() && Es10Call(channel, Es10GetEuiccInfo1Request(), response)) {
        Es10ParseEuiccInfo1(response, domain.info);
    }
    domain.profiles_error = ReadProfiles(channel, domain.profiles);
    std::vector<NotificationMeta> notes;
    if (Es10Call(channel, Es10ListNotificationRequest(), response) && Es10ParseListNotification(response, notes) == 0) {
        domain.notifications = static_cast<int>(notes.size());
    }
    return true;
}

static std::string ReadEstkField(ApduChannel& channel, uint8_t p1) {
    Bytes data;
    uint16_t sw = 0;
    if (!channel.Transmit({0x00, 0x00, p1, 0x00, 0x00}, data, sw) || sw != 0x9000) {
        return {};
    }
    std::string text;
    for (uint8_t c : data) {
        if (c >= 0x20 && c < 0x7F) {
            text.push_back(static_cast<char>(c));
        }
    }
    return text.size() > 31 ? text.substr(0, 31) : text;
}

static void ReadEstkProduct(AtPort& port, ScanResult& result) {
    ApduChannel channel(port);
    if (!channel.Open(Bytes(kEstkProductAid, kEstkProductAid + sizeof(kEstkProductAid)))) {
        return;
    }
    result.estk_sku = ReadEstkField(channel, 0x03);
    const std::string boot = ReadEstkField(channel, 0x01);
    const std::string fw = ReadEstkField(channel, 0x02);
    result.estk_firmware = !boot.empty() && !fw.empty() ? boot + "-" + fw : fw;
    channel.Close();
}

ScanResult Scan(AtPort& port) {
    ScanResult result;
    std::string response;
    if (!port.Exec("AT+CPIN?", response, 3000)) {
        const int cme = ParseCmeError(response);
        if (cme == 10 || response.find("NOT INSERTED") != std::string::npos) {
            result.fail = ScanFail::NoSim;
            result.last_cme = cme;
            return result;
        }
    }
    size_t count = 0;
    const IsdrAid* table = IsdrAidTable(count);
    ApduChannel channel(port);
    bool any_open = false;
    bool estk_hit = false;
    for (size_t i = 0; i < count; ++i) {
        if (!result.domains.empty() && !(estk_hit && table[i].estk)) {
            break;
        }
        ++result.tried;
        if (!OpenIsdr(channel, static_cast<int>(i))) {
            result.last_cme = channel.last_cme();
            continue;
        }
        any_open = true;
        Domain domain;
        domain.aid_index = static_cast<int>(i);
        const bool ok = ReadDomain(channel, domain);
        if (!ok) {
            result.last_sw = channel.last_sw();
        }
        channel.Close();
        if (!ok) {
            continue;
        }
        bool duplicate = false;
        for (const auto& d : result.domains) {
            duplicate = duplicate || d.eid == domain.eid;
        }
        if (!duplicate) {
            estk_hit = estk_hit || table[i].estk;
            result.domains.push_back(std::move(domain));
        }
    }
    if (result.domains.empty()) {
        if (any_open) {
            result.fail = ScanFail::NotEuicc;
        } else if (channel.Open(Bytes(kUsimPartialAid, kUsimPartialAid + sizeof(kUsimPartialAid)))) {
            channel.Close();
            result.fail = ScanFail::NotEuicc;
        } else {
            result.fail = ScanFail::ModemRejected;
        }
        return result;
    }
    if (estk_hit) {
        ReadEstkProduct(port, result);
    }
    return result;
}

int EnableProfileWithRetry(ApduChannel& channel, const Bytes& iccid_bcd, SleepFn sleep, int& attempts) {
    attempts = 0;
    Bytes request;
    if (!Es10EnableProfileRequest(iccid_bcd, false, request)) {
        return -1;
    }
    constexpr int kCatBusyRetries = 3;
    for (int attempt = 0;; ++attempt) {
        ++attempts;
        Bytes response;
        if (!Es10Call(channel, request, response)) {
            return -1;
        }
        const int code = Es10ParseResultCode(response, 0xBF31);
        if (code != kEs10EnableCatBusy || attempt >= kCatBusyRetries) {
            return code;
        }
        // catBusy：卡的 STK 正忙（如刚切过射频），稍后重试即可
        if (sleep) {
            sleep(800);
        }
    }
}

int SetNickname(ApduChannel& channel, const Bytes& iccid_bcd, const std::string& nickname) {
    Bytes request, response;
    if (!Es10SetNicknameRequest(iccid_bcd, nickname, request) || !Es10Call(channel, request, response)) {
        return -1;
    }
    return Es10ParseResultCode(response, 0xBF29);
}

}  // namespace esim
