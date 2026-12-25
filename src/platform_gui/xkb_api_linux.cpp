#include "platform_gui/xkb_api_linux.h"

#include <dlfcn.h>

namespace kt::platform::xkb {

namespace {

struct Loaded {
    Api api;
    bool ok = false;
    std::string why;
};

Loaded load() {
    Loaded l;
    void* lib = dlopen("libxkbcommon.so.0", RTLD_NOW | RTLD_LOCAL);   // soname only
    if (!lib) {
        l.why = "libxkbcommon.so.0 is not available";
        return l;
    }
#define KT_XKB_LOAD(name, required)                                       \
    l.api.name = reinterpret_cast<decltype(&::name)>(dlsym(lib, #name));  \
    if ((required) && !l.api.name) {                                      \
        l.why = "libxkbcommon.so.0 lacks " #name;                         \
        return l;                                                         \
    }
    KT_XKB_FUNCS(KT_XKB_LOAD)
#undef KT_XKB_LOAD
    l.ok = true;
    return l;
}

}  // namespace

const Api* api(std::string* why) {
    static const Loaded l = load();
    if (!l.ok) {
        if (why) *why = l.why;
        return nullptr;
    }
    return &l.api;
}

}  // namespace kt::platform::xkb
