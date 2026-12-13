#include "sms_model.h"

#include <algorithm>
#include <cctype>

SmsMergeResult SmsMergeIncoming(std::vector<SmsMessage>& messages, const sms::Deliver& deliver, uint32_t hash,
                                int64_t now, uint32_t& next_id) {
    for (const auto& message : messages) {
        if (!message.outgoing &&
            std::find(message.pdu_hashes.begin(), message.pdu_hashes.end(), hash) != message.pdu_hashes.end()) {
            return SmsMergeResult::Duplicate;
        }
    }
    const sms::ConcatInfo& concat = deliver.concat;
    if (concat.present && concat.total > 1) {
        // 从新到旧找同一引用号、同样总段数且该段还空着的长短信
        for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
            SmsMessage& message = *it;
            if (message.outgoing || message.concat_total != concat.total || message.concat_ref != concat.ref) {
                continue;
            }
            if (now - message.received_at > kSmsConcatWindowS && message.received_at != 0) {
                continue;
            }
            const size_t slot = concat.seq - 1;
            if (slot >= message.have.size() || message.have[slot]) {
                continue;
            }
            message.segments[slot] = deliver.text;
            message.have[slot] = true;
            message.pdu_hashes.push_back(hash);
            message.read = false;
            if (concat.seq == 1 && deliver.timestamp != 0) {
                message.timestamp = deliver.timestamp;  // 以首段时间为准
            }
            return SmsMergeResult::Merged;
        }
    }
    SmsMessage message;
    message.id = next_id++;
    message.timestamp = deliver.timestamp != 0 ? deliver.timestamp : now;
    message.received_at = now;
    message.pdu_hashes.push_back(hash);
    if (concat.present && concat.total > 1) {
        message.concat_ref = concat.ref;
        message.concat_total = concat.total;
        message.segments.assign(concat.total, std::string());
        message.have.assign(concat.total, false);
        message.segments[concat.seq - 1] = deliver.text;
        message.have[concat.seq - 1] = true;
    } else {
        message.text = deliver.text;
    }
    messages.push_back(std::move(message));
    return SmsMergeResult::Added;
}

std::string SmsMessageText(const SmsMessage& message) {
    if (message.concat_total == 0) {
        return message.text;
    }
    std::string text;
    for (size_t i = 0; i < message.segments.size(); ++i) {
        text += i < message.have.size() && message.have[i] ? message.segments[i] : std::string("…");
    }
    return text;
}

uint8_t SmsMessageSegmentsHave(const SmsMessage& message) {
    return static_cast<uint8_t>(std::count(message.have.begin(), message.have.end(), true));
}

SmsCompleteness SmsMessageCompleteness(const SmsMessage& message, int64_t now) {
    if (message.concat_total == 0 || SmsMessageSegmentsHave(message) >= message.concat_total) {
        return SmsCompleteness::Complete;
    }
    return now - message.received_at > kSmsIncompleteAfterS ? SmsCompleteness::Incomplete
                                                              : SmsCompleteness::Receiving;
}

std::string SmsThreadKey(const std::string& address) {
    std::string digits;
    bool alnum = false;
    for (char c : address) {
        if (c >= '0' && c <= '9') {
            digits.push_back(c);
        } else if (std::isalpha(static_cast<unsigned char>(c))) {
            alnum = true;
        }
    }
    if (!alnum && !digits.empty()) {
        return "n" + (digits.size() > 11 ? digits.substr(digits.size() - 11) : digits);
    }
    std::string key = "a";
    for (char c : address) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        } else if (static_cast<unsigned char>(c) >= 0x80) {
            // 非 ASCII 名称：按字节十六进制，保证文件名安全
            static const char kHex[] = "0123456789abcdef";
            key.push_back(kHex[static_cast<unsigned char>(c) >> 4]);
            key.push_back(kHex[static_cast<unsigned char>(c) & 0x0F]);
        }
        if (key.size() >= 40) {
            break;
        }
    }
    return key.size() > 1 ? key : std::string("unknown");
}
