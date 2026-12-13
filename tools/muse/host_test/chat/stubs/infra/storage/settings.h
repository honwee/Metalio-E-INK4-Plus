// 主机测试桩：内存里的「NVS」。
#pragma once
#include <string>
class Settings {
public:
    Settings(const std::string& ns, bool read_write = false);
    bool GetBool(const std::string& key, bool default_value = false);
    bool SetBool(const std::string& key, bool value);
    std::string GetString(const std::string& key, const std::string& default_value = "");
    bool SetString(const std::string& key, const std::string& value);
    bool Commit() { return true; }
private:
    std::string ns_;
};
