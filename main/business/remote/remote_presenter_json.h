#pragma once

// 副屏协议（Metalio Presenter）的 JSON 负载：Mac 发来的 STATE / HELLO 解析，设备回的 HELLO_ACK / CMD 组包。
// 只依赖 cJSON，主机单测直接编译。字段定义见 docs/presenter_protocol.md。

#include <cstddef>
#include <cstdint>
#include <string>

namespace remote {

constexpr size_t kMaxNotesBytes = 8 * 1024;   // 协议约定 ≤4KB，留余量；超出按 UTF-8 边界截断
constexpr size_t kMaxScriptBytes = 8 * 1024;  // 协议约定 ≤6KB
constexpr size_t kMaxTitleBytes = 256;
constexpr size_t kMaxHostNameBytes = 63;

struct PresenterState {
    std::string app;         // keynote | powerpoint | other
    std::string source;      // keynote | powerpoint | reveal | slidev | marp | html | script（可缺省）
    bool playing = false;
    int slide = 0;           // 从 1 开始；0 = 未知
    int total = 0;           // 0 = 未知
    std::string title;       // 当前页标题
    std::string notes;       // 演讲者备注
    std::string script;      // 口播稿（有则优先显示）
    std::string next_title;  // 下一页标题
    int64_t started_at = 0;  // 开始放映的 Unix 秒；0 = 未知
    int countdown_s = 0;     // Mac 侧设定的演讲总时长；0 = 不倒计时

    bool operator==(const PresenterState& o) const {
        return app == o.app && source == o.source && playing == o.playing && slide == o.slide && total == o.total &&
               title == o.title && notes == o.notes && script == o.script && next_title == o.next_title &&
               started_at == o.started_at && countdown_s == o.countdown_s;
    }
};

/** @brief 解析 STATE；不是 JSON 对象时返回 false。缺省字段取默认值，类型不符的字段忽略。 */
bool ParsePresenterState(const char* json, size_t length, PresenterState& out);

/** @brief 解析 HELLO：{"ver":1,"name":"主机名"}；name 截到 kMaxHostNameBytes。 */
bool ParseHello(const char* json, size_t length, int& version, std::string& name);

/** @brief HELLO_ACK：{"ver":1,"thumb_w":W,"thumb_h":H,"next_w":W2,"next_h":H2,"mtu":N} */
std::string BuildHelloAck(int thumb_w, int thumb_h, int next_w, int next_h, int mtu);

/** @brief CMD：{"cmd":"next|prev|start|stop|black"}；带参数的见下面两个。 */
std::string BuildCmd(const char* cmd);
/** @brief {"cmd":"goto","slide":n} */
std::string BuildGotoCmd(int slide);
/** @brief {"cmd":"countdown","seconds":n} */
std::string BuildCountdownCmd(int seconds);

/** @brief 按 UTF-8 字符边界截断到最多 max_bytes 字节。 */
void TruncateUtf8(std::string& text, size_t max_bytes);

}  // namespace remote
