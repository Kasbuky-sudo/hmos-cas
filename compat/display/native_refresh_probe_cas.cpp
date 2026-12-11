// Host-only contract artifact. Runtime use is a separate parent-controlled gate.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace refresh_probe {
struct Mode {
    int32_t width, height;
    uint32_t hz;
    int32_t id;
};
struct Snapshot {
    uint64_t screen = UINT64_MAX;
    int32_t policy = 0;
    Mode active{-1, -1, 0, -1};
    std::vector<Mode> supported;
};
enum class Action { Query, ModeId, Hz };
struct Options { Action action = Action::Query; uint32_t value = 0; };

bool number(const char *text, uint32_t &value)
{
    if (!text || !*text) return false;
    uint64_t n = 0;
    for (const unsigned char *p = reinterpret_cast<const unsigned char *>(text); *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        n = n * 10 + (*p - '0');
        if (n > UINT32_MAX) return false;
    }
    value = static_cast<uint32_t>(n);
    return true;
}
bool parse(int argc, char **argv, Options &o)
{
    if (argc == 2 && !std::strcmp(argv[1], "--query")) return true;
    if (argc != 3 || !number(argv[2], o.value)) return false;
    if (!std::strcmp(argv[1], "--mode-id")) {
        o.action = Action::ModeId;
        return o.value <= static_cast<uint32_t>(INT32_MAX);
    }
    if (!std::strcmp(argv[1], "--hz") && (o.value == 60 || o.value == 120)) {
        o.action = Action::Hz;
        return true;
    }
    return false;
}
bool same(const Mode &a, const Mode &b)
{
    return a.id == b.id && a.width == b.width && a.height == b.height && a.hz == b.hz;
}
bool valid(const Mode &m) { return m.id >= 0 && m.width > 0 && m.height > 0 && m.hz > 0; }
uint64_t hash_word(uint64_t h, uint32_t v)
{
    for (unsigned i = 0; i != 4; ++i) { h ^= (v >> (8 * i)) & 255; h *= UINT64_C(1099511628211); }
    return h;
}
uint64_t mode_hash(const Mode &m)
{
    uint64_t h = UINT64_C(14695981039346656037);
    for (uint32_t n : {static_cast<uint32_t>(m.id), static_cast<uint32_t>(m.width),
                      static_cast<uint32_t>(m.height), m.hz}) h = hash_word(h, n);
    return h;
}
bool validate(const Snapshot &s, const char *&error)
{
    if (s.screen == UINT64_MAX) { error = "default_screen_unavailable"; return false; }
    if (s.supported.empty() || s.supported.size() > 256) { error = "supported_modes_empty_or_schema_limit"; return false; }
    if (!valid(s.active)) { error = "active_readback_invalid_or_IPC_failure"; return false; }
    bool found = false;
    for (size_t i = 0; i < s.supported.size(); ++i) {
        if (!valid(s.supported[i])) { error = "supported_mode_invalid"; return false; }
        found |= same(s.active, s.supported[i]);
        for (size_t j = 0; j < i; ++j)
            if (s.supported[i].id == s.supported[j].id) { error = "duplicate_supported_ID"; return false; }
    }
    if (!found) { error = "active_not_in_supported_readback"; return false; }
    return true;
}
bool select(const Snapshot &s, const Options &o, Mode &chosen, const char *&error)
{
    size_t count = 0;
    for (const auto &m : s.supported) {
        bool match = o.action == Action::ModeId ? static_cast<uint32_t>(m.id) == o.value :
            m.hz == o.value && m.width == s.active.width && m.height == s.active.height;
        if (match) { chosen = m; ++count; }
    }
    if (count != 1) { error = count ? "ambiguous_hz_use_returned_mode_id" : "requested_mode_not_supported"; return false; }
    return true;
}
void print_mode(const Mode &m)
{
    std::printf("{\"id\":%d,\"width\":%d,\"height\":%d,\"hz\":%u}", m.id, m.width, m.height, m.hz);
}
void print_snapshot(const char *phase, const Snapshot &s)
{
    std::printf("{\"event\":\"snapshot\",\"phase\":\"%s\",\"screen_id\":%llu,\"policy_mode\":%d,\"policy_is_hardware_hz\":false,\"active\":",
        phase, static_cast<unsigned long long>(s.screen), s.policy);
    print_mode(s.active);
    std::printf(",\"active_fields_fnv1a64\":\"%016llx\",\"supported\":[", static_cast<unsigned long long>(mode_hash(s.active)));
    for (size_t i = 0; i < s.supported.size(); ++i) { if (i) std::putchar(','); print_mode(s.supported[i]); }
    std::puts("]}");
}
int fail(int code, const char *error)
{
    std::printf("{\"event\":\"error\",\"reason\":\"%s\",\"exit\":%d,\"hardware_gate\":\"NOT RUN\"}\n", error, code);
    return code;
}
struct Result {
    bool request_called = false;
    uint32_t request_status = UINT32_MAX;
    int32_t selected_id = -1;
    bool readback_match = false, policy_unchanged = false;
    // A client return or matching RS state never proves a panel timing change.
    bool hardware_verified = false;
};
template <class Backend> int execute(Backend &backend, const Options &o, Result &result)
{
    Snapshot before;
    const char *error = "snapshot_failed";
    if (!backend.snapshot(before)) return fail(5, "before_get_failed");
    print_snapshot("before", before);
    if (!validate(before, error)) return fail(5, error);
    if (o.action == Action::Query) {
        std::puts("{\"event\":\"query_complete\",\"rs_request_called\":false,\"permission_validation\":\"NOT RUN\",\"hardware_gate\":\"NOT RUN\",\"hardware_hz\":null}");
        return 0;
    }
    Mode selected{};
    if (!select(before, o, selected, error)) return fail(5, error);
    result.selected_id = selected.id;
    result.request_called = true;
    result.request_status = backend.set(before.screen, static_cast<uint32_t>(selected.id));
    std::printf("{\"event\":\"rs_request\",\"screen_id\":%llu,\"selected_supported_id\":%d,\"selected_supported_hz\":%u,\"status\":%u}\n",
        static_cast<unsigned long long>(before.screen), selected.id, selected.hz, result.request_status);
    Snapshot after;
    bool got_after = backend.snapshot(after);
    if (got_after) print_snapshot("after", after);
    result.readback_match = got_after && after.screen == before.screen && validate(after, error) && same(after.active, selected);
    result.policy_unchanged = got_after && after.policy == before.policy;
    std::printf("{\"event\":\"request_result\",\"rs_request_returned_zero\":%s,\"active_readback_match\":%s,\"policy_unchanged\":%s,\"permission_validation\":\"NOT RUN\",\"hardware_gate\":\"NOT RUN\",\"hardware_hz\":null}\n",
        result.request_status == 0 ? "true" : "false", result.readback_match ? "true" : "false", result.policy_unchanged ? "true" : "false");
    if (result.request_status != 0) return fail(6, "RS_request_nonzero");
    if (!result.readback_match) return fail(7, got_after ? "active_readback_mismatch_or_invalid" : "after_get_failed");
    if (!result.policy_unchanged) return fail(8, "policy_changed_concurrently_no_policy_write_performed");
    return 0; // Verified client request + RS readback only; hardware remains NOT RUN.
}
} // namespace refresh_probe

#ifndef REFRESH_PROBE_HOST_TEST
#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>
#include <type_traits>
#include "rs_screen_mode_info.h"

// Opaque client, exact declarations from pinned current rs_interfaces.h.
// No object allocation, reconstructed class layout, member-pointer trick or vtable calls.
namespace OHOS { namespace Rosen { class RSInterfaces; } }
namespace {
using Client = OHOS::Rosen::RSInterfaces;
using NativeMode = OHOS::Rosen::RSScreenModeInfo;
using InstanceFn = Client &(*)();
using ScreenFn = uint64_t (*)(Client *);
using ModesFn = std::vector<NativeMode> (*)(Client *, uint64_t);
using ActiveFn = NativeMode (*)(Client *, uint64_t);
using SetFn = uint32_t (*)(Client *, uint64_t, uint32_t);
using PolicyFn = int32_t (*)(Client *);
static_assert(sizeof(NativeMode) == 48 && alignof(NativeMode) == 8, "current donor Parcelable layout mismatch");
static_assert(sizeof(std::vector<NativeMode>) == 24 && alignof(std::vector<NativeMode>) == 8, "current donor vector ABI mismatch");
static_assert(sizeof(uint64_t) == 8 && sizeof(uint32_t) == 4, "ScreenId/mode ID ABI mismatch");

template <class F> F symbol(void *library, const char *name)
{
    dlerror();
    void *p = dlsym(library, name);
    const char *error = dlerror();
    if (error || !p) { std::fprintf(stderr, "dlsym %s: %s\n", name, error ? error : "null"); return nullptr; }
    return reinterpret_cast<F>(p);
}
struct NativeBackend {
    void *library = nullptr;
    Client *client = nullptr;
    ScreenFn screen = nullptr;
    ModesFn modes = nullptr;
    ActiveFn active = nullptr;
    SetFn apply = nullptr;
    PolicyFn policy = nullptr;
    bool load()
    {
        library = dlopen("librender_service_client.z.so", RTLD_NOW | RTLD_LOCAL);
        if (!library) { std::fprintf(stderr, "dlopen: %s\n", dlerror()); return false; }
        auto instance = symbol<InstanceFn>(library, "_ZN4OHOS5Rosen12RSInterfaces11GetInstanceEv");
        screen = symbol<ScreenFn>(library, "_ZN4OHOS5Rosen12RSInterfaces18GetDefaultScreenIdEv");
        modes = symbol<ModesFn>(library, "_ZN4OHOS5Rosen12RSInterfaces23GetScreenSupportedModesEm");
        active = symbol<ActiveFn>(library, "_ZN4OHOS5Rosen12RSInterfaces19GetScreenActiveModeEm");
        apply = symbol<SetFn>(library, "_ZN4OHOS5Rosen12RSInterfaces19SetScreenActiveModeEmj");
        policy = symbol<PolicyFn>(library, "_ZN4OHOS5Rosen12RSInterfaces25GetCurrentRefreshRateModeEv");
        if (!instance || !screen || !modes || !active || !apply || !policy) return false;
        client = &instance();
        return client != nullptr;
    }
    static refresh_probe::Mode fields(const NativeMode &m)
    {
        return {m.GetScreenWidth(), m.GetScreenHeight(), m.GetScreenRefreshRate(), m.GetScreenModeId()};
    }
    bool snapshot(refresh_probe::Snapshot &out)
    {
        out.screen = screen(client);
        if (out.screen == UINT64_MAX) return false;
        // C++ typed returns let the compiler supply x8 sret and real destructors.
        auto returned = modes(client, out.screen);
        if (returned.size() > 256) return false;
        out.supported.clear();
        for (const auto &m : returned) out.supported.push_back(fields(m));
        out.active = fields(active(client, out.screen));
        out.policy = policy(client); // Enum-like policy, never interpreted as hardware Hz.
        return true;
    }
    uint32_t set(uint64_t screen_id, uint32_t mode_id) { return apply(client, screen_id, mode_id); }
    // Keep the module loaded until process exit: real returned objects may retain its code.
};
void timed_out(int)
{
    constexpr char message[] = "{\"event\":\"error\",\"reason\":\"RS_client_timeout\",\"exit\":124,\"hardware_gate\":\"NOT RUN\"}\n";
    (void)!write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(124);
}
}
int main(int argc, char **argv)
{
    refresh_probe::Options options;
    if (!refresh_probe::parse(argc, argv, options)) {
        std::fputs("Usage: native_refresh_probe_cas --query | --mode-id RETURNED_ID | --hz {60|120}\n", stderr);
        return 2;
    }
    setbuf(stdout, nullptr);
    struct sigaction sa{};
    sa.sa_handler = timed_out;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, nullptr);
    alarm(15);
    std::printf("{\"event\":\"identity\",\"uid\":%u,\"euid\":%u,\"gid\":%u,\"token_setup\":\"NONE_parent_owned\",\"permission_validation\":\"NOT RUN\",\"hardware_gate\":\"NOT RUN\"}\n",
        unsigned(getuid()), unsigned(geteuid()), unsigned(getgid()));
    NativeBackend backend;
    if (!backend.load()) return refresh_probe::fail(3, "native_client_load_or_symbol_failed");
    refresh_probe::Result result;
    return refresh_probe::execute(backend, options, result);
}
#endif
