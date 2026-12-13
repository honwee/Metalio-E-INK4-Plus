#pragma once
#include <string>
struct MuseStoreInfo {
    bool loaded = true;
    bool paired = true;
    bool read_failed = false;
    char node_id[40] = "gadget-chat01";
};
inline MuseStoreInfo MuseStoreGetInfo() { return {}; }
inline std::string MuseStoreDefaultNodeId() { return "gadget-chat01"; }
