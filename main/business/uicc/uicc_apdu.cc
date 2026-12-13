#include "business/uicc/uicc_apdu.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace uicc {

std::string HexEncode(const uint8_t* data, size_t size) {
    static const char kDigits[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0F]);
    }
    return out;
}

static int HexValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}

bool HexDecode(const std::string& hex, Bytes& out) {
    if (hex.size() % 2 != 0) {
        return false;
    }
    Bytes result;
    result.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = HexValue(hex[i]);
        const int lo = HexValue(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        result.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    out.swap(result);
    return true;
}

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

AtResult OpenLogicalChannel(AtPort& port, const Bytes& aid, uint32_t timeout_ms, int& channel, int& cme) {
    channel = -1;
    cme = -1;
    if (aid.empty() || aid.size() > 16) {
        return AtResult::BadArgument;
    }
    std::string response;
    if (!port.Exec("AT+CCHO=\"" + HexEncode(aid) + "\"", response, timeout_ms)) {
        cme = ParseCmeError(response);
        return AtResult::AtFailed;
    }
    const int parsed = ParseCcho(response);
    if (parsed < 1 || parsed > 19) {
        return AtResult::BadResponse;
    }
    channel = parsed;
    return AtResult::Ok;
}

bool CloseLogicalChannel(AtPort& port, int channel, uint32_t timeout_ms) {
    if (channel < 1 || channel > 19) {
        return false;
    }
    char command[24];
    std::snprintf(command, sizeof(command), "AT+CCHC=%d", channel);
    std::string response;
    return port.Exec(command, response, timeout_ms);
}

AtResult TransmitLogical(AtPort& port, int channel, const Bytes& apdu, uint32_t timeout_ms, Bytes& raw, int& cme) {
    cme = -1;
    if (channel < 1 || channel > 19 || apdu.size() < 4 || apdu.size() > 261) {
        return AtResult::BadArgument;
    }
    const std::string hex = HexEncode(apdu);
    std::string command;
    command.reserve(hex.size() + 24);
    char head[32];
    std::snprintf(head, sizeof(head), "AT+CGLA=%d,%u,\"", channel, static_cast<unsigned>(hex.size()));
    command.append(head).append(hex).append("\"");
    std::string response;
    if (!port.Exec(command, response, timeout_ms)) {
        cme = ParseCmeError(response);
        return AtResult::AtFailed;
    }
    return ParseCgla(response, raw) ? AtResult::Ok : AtResult::BadResponse;
}

}  // namespace uicc
