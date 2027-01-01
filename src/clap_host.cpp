#include "clap_host.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unordered_set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <poll.h>
#else
#include <dlfcn.h>
#include <poll.h>
#endif

namespace clap_backend {

namespace {

namespace fs = std::filesystem;

char *dup_cstr(const std::string &s) {
    char *copy = static_cast<char *>(std::malloc(s.size() + 1));
    if (copy) {
        std::memcpy(copy, s.c_str(), s.size() + 1);
    }
    return copy;
}

std::string to_lower_ascii(std::string s) {
    for (char &c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool ends_with_clap(const std::string &path) {
    if (path.size() <= 5) {
        return false;
    }
    const std::string filename = fs::path(path).filename().string();
    if (filename.size() <= 5) {
        return false;
    }
    return to_lower_ascii(filename.substr(filename.size() - 5)) == ".clap";
}

std::string canonical_or_raw(const std::string &path) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::path(path), ec);
    return ec ? path : p.string();
}

void split_path_list(const std::string &list, std::vector<std::string> &out) {
#if defined(_WIN32)
    constexpr char SEP = ';';
#else
    constexpr char SEP = ':';
#endif
    size_t start = 0;
    while (start <= list.size()) {
        size_t pos = list.find(SEP, start);
        std::string item = (pos == std::string::npos) ? list.substr(start) : list.substr(start, pos - start);
        if (!item.empty()) {
            out.push_back(item);
        }
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
}

std::string resolve_binary_inside_bundle(const std::string &bundle_path) {
    std::error_code ec;
    fs::path p(bundle_path);
    if (fs::is_regular_file(p, ec)) {
        return bundle_path;
    }
    if (!fs::is_directory(p, ec)) {
        return {};
    }

#if defined(__APPLE__)
    // macOS .clap bundles are CFBundles (loaded directly via CFBundleCreate),
    // but keep Contents/MacOS lookup as fallback.
    fs::path macos_dir = p / "Contents" / "MacOS";
    if (fs::is_directory(macos_dir, ec)) {
        fs::path stem_bin = macos_dir / p.stem();
        if (fs::is_regular_file(stem_bin, ec)) {
            return stem_bin.string();
        }
        for (const auto &entry : fs::directory_iterator(macos_dir, ec)) {
            if (!ec && entry.is_regular_file(ec)) {
                return entry.path().string();
            }
        }
    }
#else
    // Some Linux/Windows CLAP plugins are packaged as a directory <Name>.clap/<Name>.clap
    // or contain a single .clap binary inside the directory.
    fs::path same_name = p / p.filename();
    if (fs::is_regular_file(same_name, ec)) {
        return same_name.string();
    }
    for (const auto &entry : fs::directory_iterator(p, ec)) {
        if (!ec && entry.is_regular_file(ec) && ends_with_clap(entry.path().filename().string())) {
            return entry.path().string();
        }
    }
#endif
    return {};
}

std::string make_param_symbol(const std::string &name, clap_id id, std::unordered_set<std::string> &used) {
    std::string sym;
    sym.reserve(name.size());
    bool prev_underscore = false;
    for (unsigned char c : name) {
        if (std::isalnum(c)) {
            sym.push_back(static_cast<char>(std::tolower(c)));
            prev_underscore = false;
        } else if (!sym.empty() && !prev_underscore) {
            sym.push_back('_');
            prev_underscore = true;
        }
    }
    while (!sym.empty() && sym.back() == '_') {
        sym.pop_back();
    }
    if (sym.empty()) {
        sym = "param_" + std::to_string(id);
    }
    if (used.find(sym) != used.end()) {
        sym += "_" + std::to_string(id);
    }
    used.insert(sym);
    return sym;
}

std::mutex g_module_registry_mutex;
std::unordered_map<std::string, std::weak_ptr<ClapModule>> g_module_registry;

} // namespace

// --- ClapModule ---

ClapModule::~ClapModule() {
    if (initialized && entry != nullptr && entry->deinit != nullptr) {
        entry->deinit();
    }
    initialized = false;
    entry = nullptr;

    if (os_handle != nullptr) {
#if defined(_WIN32)
        FreeLibrary(static_cast<HMODULE>(os_handle));
#elif defined(__APPLE__)
        if (is_cf_bundle) {
            auto bundle = static_cast<CFBundleRef>(os_handle);
            CFBundleUnloadExecutable(bundle);
            CFRelease(bundle);
        } else {
            dlclose(os_handle);
        }
#else
        dlclose(os_handle);
#endif
        os_handle = nullptr;
    }
}

std::shared_ptr<ClapModule> ClapModule::acquire(const std::string &raw_bundle_path) {
    if (raw_bundle_path.empty()) {
        return nullptr;
    }

    const std::string key = canonical_or_raw(raw_bundle_path);

    std::lock_guard<std::mutex> lock(g_module_registry_mutex);
    auto it = g_module_registry.find(key);
    if (it != g_module_registry.end()) {
        if (auto existing = it->second.lock()) {
            return existing;
        }
    }

    auto mod = std::make_shared<ClapModule>();
    mod->bundle_path = key;

    std::error_code ec;
    const bool is_dir = fs::is_directory(fs::path(key), ec);

#if defined(__APPLE__)
    if (is_dir) {
        CFStringRef cf_path = CFStringCreateWithCString(kCFAllocatorDefault, key.c_str(), kCFStringEncodingUTF8);
        if (cf_path != nullptr) {
            CFURLRef url = CFURLCreateWithFileSystemPath(kCFAllocatorDefault, cf_path, kCFURLPOSIXPathStyle, true);
            CFRelease(cf_path);
            if (url != nullptr) {
                CFBundleRef bundle = CFBundleCreate(kCFAllocatorDefault, url);
                CFRelease(url);
                if (bundle != nullptr) {
                    if (CFBundleLoadExecutable(bundle)) {
                        mod->os_handle = bundle;
                        mod->is_cf_bundle = true;
                        mod->binary_path = key;
                        mod->entry = static_cast<const clap_plugin_entry_t *>(
                            CFBundleGetDataPointerForName(bundle, CFSTR("clap_entry")));
                    } else {
                        CFRelease(bundle);
                    }
                }
            }
        }
    }
    if (mod->os_handle == nullptr) {
        mod->binary_path = resolve_binary_inside_bundle(key);
        if (mod->binary_path.empty()) {
            return nullptr;
        }
        mod->os_handle = dlopen(mod->binary_path.c_str(), RTLD_LOCAL | RTLD_LAZY);
        if (mod->os_handle == nullptr) {
            std::fprintf(stderr, "clap-host: dlopen failed for '%s': %s\n", mod->binary_path.c_str(), dlerror());
            return nullptr;
        }
        mod->entry = static_cast<const clap_plugin_entry_t *>(dlsym(mod->os_handle, "clap_entry"));
    }
#elif defined(_WIN32)
    (void)is_dir;
    mod->binary_path = resolve_binary_inside_bundle(key);
    if (mod->binary_path.empty()) {
        return nullptr;
    }
    HMODULE handle = LoadLibraryExA(mod->binary_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (handle == nullptr) {
        std::fprintf(stderr, "clap-host: LoadLibrary failed for '%s' (Win32 error %lu)\n", mod->binary_path.c_str(),
                     static_cast<unsigned long>(GetLastError()));
        return nullptr;
    }
    mod->os_handle = handle;
    mod->entry = reinterpret_cast<const clap_plugin_entry_t *>(GetProcAddress(handle, "clap_entry"));
#else
    (void)is_dir;
    mod->binary_path = resolve_binary_inside_bundle(key);
    if (mod->binary_path.empty()) {
        return nullptr;
    }
    mod->os_handle = dlopen(mod->binary_path.c_str(), RTLD_LOCAL | RTLD_LAZY);
    if (mod->os_handle == nullptr) {
        std::fprintf(stderr, "clap-host: dlopen failed for '%s': %s\n", mod->binary_path.c_str(), dlerror());
        return nullptr;
    }
    mod->entry = static_cast<const clap_plugin_entry_t *>(dlsym(mod->os_handle, "clap_entry"));
#endif

    if (mod->entry == nullptr) {
        std::fprintf(stderr, "clap-host: '%s' does not export clap_entry\n", key.c_str());
        return nullptr;
    }

    if (!clap_version_is_compatible(mod->entry->clap_version)) {
        std::fprintf(stderr, "clap-host: '%s' has incompatible CLAP version %u.%u.%u\n", key.c_str(),
                     mod->entry->clap_version.major, mod->entry->clap_version.minor, mod->entry->clap_version.revision);
        return nullptr;
    }

    if (mod->entry->init == nullptr || !mod->entry->init(mod->bundle_path.c_str())) {
        std::fprintf(stderr, "clap-host: clap_entry->init() failed for '%s'\n", key.c_str());
        return nullptr;
    }

    mod->initialized = true;
    g_module_registry[key] = mod;
    return mod;
}

const clap_plugin_factory_t *ClapModule::get_plugin_factory() const {
    if (!initialized || entry == nullptr || entry->get_factory == nullptr) {
        return nullptr;
    }
    return static_cast<const clap_plugin_factory_t *>(entry->get_factory(CLAP_PLUGIN_FACTORY_ID));
}

// --- URI & Discovery Helpers ---

bool parse_clap_uri(const std::string &uri, std::string &out_bundle_path, std::string &out_plugin_id) {
    out_bundle_path.clear();
    out_plugin_id.clear();

    if (uri.empty()) {
        return false;
    }

    const std::string lower = to_lower_ascii(uri);
    if (lower.rfind("clap://", 0) == 0) {
        out_plugin_id = uri.substr(7);
        return !out_plugin_id.empty();
    }

    const size_t split = lower.find(".clap#");
    if (split != std::string::npos) {
        out_bundle_path = uri.substr(0, split + 5);
        out_plugin_id = uri.substr(split + 6);
        return !out_bundle_path.empty();
    }

    if (ends_with_clap(uri)) {
        out_bundle_path = uri;
        return true;
    }

    return false;
}

std::vector<std::string> get_search_directories(const std::string &custom_search_path) {
    std::vector<std::string> dirs;

    if (!custom_search_path.empty()) {
        split_path_list(custom_search_path, dirs);
    } else if (const char *env_clap = std::getenv("CLAP_PATH"); env_clap != nullptr && env_clap[0] != '\0') {
        split_path_list(env_clap, dirs);
    } else {
#if defined(_WIN32)
        if (const char *common_files = std::getenv("COMMONPROGRAMFILES")) {
            dirs.push_back((fs::path(common_files) / "CLAP").string());
        } else {
            dirs.push_back("C:\\Program Files\\Common Files\\CLAP");
        }
        if (const char *local_app_data = std::getenv("LOCALAPPDATA")) {
            dirs.push_back((fs::path(local_app_data) / "Programs" / "Common" / "CLAP").string());
        }
#elif defined(__APPLE__)
        dirs.push_back("/Library/Audio/Plug-Ins/CLAP");
        if (const char *home = std::getenv("HOME")) {
            dirs.push_back((fs::path(home) / "Library" / "Audio" / "Plug-Ins" / "CLAP").string());
        }
#else
        dirs.push_back("/usr/lib/clap");
        dirs.push_back("/usr/local/lib/clap");
        if (const char *home = std::getenv("HOME")) {
            dirs.push_back((fs::path(home) / ".clap").string());
        }
#endif
    }

    // Deduplicate while preserving order
    std::vector<std::string> unique_dirs;
    std::unordered_set<std::string> seen;
    for (const auto &d : dirs) {
        if (d.empty()) {
            continue;
        }
        std::string key = canonical_or_raw(d);
        if (seen.insert(key).second) {
            unique_dirs.push_back(d);
        }
    }
    return unique_dirs;
}

namespace {

std::vector<std::string> discover_clap_bundles(const std::string &custom_search_path) {
    std::vector<std::string> bundle_paths;
    std::unordered_set<std::string> seen_bundles;

    const auto search_dirs = get_search_directories(custom_search_path);
    for (const auto &dir : search_dirs) {
        std::error_code ec;
        const fs::path root(dir);
        if (!fs::exists(root, ec)) {
            continue;
        }
        if (ends_with_clap(root.filename().string())) {
            const std::string canon = canonical_or_raw(root.string());
            if (seen_bundles.insert(canon).second) {
                bundle_paths.push_back(canon);
            }
            continue;
        }
        if (!fs::is_directory(root, ec)) {
            continue;
        }

        auto opts = fs::directory_options::follow_directory_symlink | fs::directory_options::skip_permission_denied;
        for (fs::recursive_directory_iterator it(root, opts, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path p = it->path();
            const std::string filename = p.filename().string();
            if (!ends_with_clap(filename)) {
                continue;
            }

            if (it->is_directory(ec)) {
                // Treat .clap directory as a single bundle; do not descend inside it.
                it.disable_recursion_pending();
            }

            const std::string canon = canonical_or_raw(p.string());
            if (seen_bundles.insert(canon).second) {
                bundle_paths.push_back(canon);
            }
        }
    }

    std::sort(bundle_paths.begin(), bundle_paths.end());
    return bundle_paths;
}

} // namespace

bool resolve_clap_uri(const std::string &custom_search_path, const std::string &uri, std::string &out_bundle_path,
                      std::string &out_plugin_id) {
    if (!parse_clap_uri(uri, out_bundle_path, out_plugin_id)) {
        return false;
    }
    if (!out_bundle_path.empty()) {
        return true;
    }

    const auto bundle_paths = discover_clap_bundles(custom_search_path);
    for (const auto &bundle_path : bundle_paths) {
        auto mod = ClapModule::acquire(bundle_path);
        if (!mod) {
            continue;
        }
        const clap_plugin_factory_t *factory = mod->get_plugin_factory();
        if (factory == nullptr || factory->get_plugin_count == nullptr || factory->get_plugin_descriptor == nullptr) {
            continue;
        }
        const uint32_t count = factory->get_plugin_count(factory);
        for (uint32_t i = 0; i < count; ++i) {
            const clap_plugin_descriptor_t *desc = factory->get_plugin_descriptor(factory, i);
            if (desc != nullptr && desc->id != nullptr && out_plugin_id == desc->id) {
                out_bundle_path = bundle_path;
                return true;
            }
        }
    }
    return false;
}

std::vector<DiscoveredPlugin> scan_plugins(const std::string &custom_search_path, bool include_names) {
    std::vector<DiscoveredPlugin> results;
    std::unordered_set<std::string> seen_ids;
    const auto bundle_paths = discover_clap_bundles(custom_search_path);

    for (const auto &bundle_path : bundle_paths) {
        auto mod = ClapModule::acquire(bundle_path);
        if (!mod) {
            continue;
        }
        const clap_plugin_factory_t *factory = mod->get_plugin_factory();
        if (factory == nullptr || factory->get_plugin_count == nullptr || factory->get_plugin_descriptor == nullptr) {
            continue;
        }

        const uint32_t count = factory->get_plugin_count(factory);
        for (uint32_t i = 0; i < count; ++i) {
            const clap_plugin_descriptor_t *desc = factory->get_plugin_descriptor(factory, i);
            if (desc == nullptr || desc->id == nullptr || desc->id[0] == '\0') {
                continue;
            }
            if (!seen_ids.insert(desc->id).second) {
                continue;
            }
            DiscoveredPlugin info;
            info.uri = std::string("clap://") + desc->id;
            if (include_names) {
                info.name = (desc->name != nullptr && desc->name[0] != '\0') ? desc->name : desc->id;
            }
            results.push_back(std::move(info));
        }
    }

    return results;
}

std::string resolve_plugin_name(const std::string &custom_search_path, const std::string &uri) {
    std::string bundle_path;
    std::string target_id;
    if (!resolve_clap_uri(custom_search_path, uri, bundle_path, target_id)) {
        return {};
    }

    auto mod = ClapModule::acquire(bundle_path);
    if (!mod) {
        return {};
    }

    const clap_plugin_factory_t *factory = mod->get_plugin_factory();
    if (factory == nullptr || factory->get_plugin_count == nullptr || factory->get_plugin_descriptor == nullptr) {
        return {};
    }

    const uint32_t count = factory->get_plugin_count(factory);
    for (uint32_t i = 0; i < count; ++i) {
        const clap_plugin_descriptor_t *desc = factory->get_plugin_descriptor(factory, i);
        if (desc == nullptr || desc->id == nullptr) {
            continue;
        }
        if (target_id.empty() || target_id == desc->id) {
            return (desc->name != nullptr && desc->name[0] != '\0') ? desc->name : desc->id;
        }
    }
    return {};
}

// --- ClapInstance ---

ClapInstance::ClapInstance(double sr, int32_t block_size, std::string custom_search_path)
    : sample_rate(sr > 0.0 ? sr : 48000.0), max_frames(block_size > 0 ? block_size : 512),
      search_path(std::move(custom_search_path)), main_thread_id(std::this_thread::get_id()) {
    init_host_structs();
    process_in_events.reserve(256);
}

ClapInstance::~ClapInstance() {
    unload_plugin();
}

void ClapInstance::init_host_structs() {
    std::memset(&host, 0, sizeof(host));
    host.clap_version = CLAP_VERSION_INIT;
    host.host_data = this;
    host.name = "godot-audio-plugin-host";
    host.vendor = "godot-audio-plugin-host";
    host.url = "https://github.com/nonameentername/godot-audio-plugin-host";
    host.version = "0.1.0";
    host.get_extension = host_get_extension;
    host.request_restart = host_request_restart;
    host.request_process = host_request_process;
    host.request_callback = host_request_callback;

    host_log.log = host_log_fn;

    host_thread_check.is_main_thread = host_is_main_thread;
    host_thread_check.is_audio_thread = host_is_audio_thread;

    host_params.rescan = host_params_rescan;
    host_params.clear = host_params_clear;
    host_params.request_flush = host_params_request_flush;

    host_audio_ports.is_rescan_flag_supported = host_audio_ports_is_rescan_supported;
    host_audio_ports.rescan = host_audio_ports_rescan;

    host_note_ports.supported_dialects = host_note_ports_supported_dialects;
    host_note_ports.rescan = host_note_ports_rescan;

    host_latency.changed = host_latency_changed;

    host_state.mark_dirty = host_state_mark_dirty;

    host_gui.resize_hints_changed = host_gui_resize_hints_changed;
    host_gui.request_resize = host_gui_request_resize;
    host_gui.request_show = host_gui_request_show;
    host_gui.request_hide = host_gui_request_hide;
    host_gui.closed = host_gui_closed;

    host_timer_support.register_timer = host_timer_register;
    host_timer_support.unregister_timer = host_timer_unregister;

#if !defined(_WIN32)
    host_posix_fd_support.register_fd = host_posix_fd_register;
    host_posix_fd_support.modify_fd = host_posix_fd_modify;
    host_posix_fd_support.unregister_fd = host_posix_fd_unregister;
#endif
}

void ClapInstance::set_main_thread_to_current() {
    std::lock_guard<std::mutex> lock(thread_id_mutex);
    main_thread_id = std::this_thread::get_id();
}

const void *CLAP_ABI ClapInstance::host_get_extension(const clap_host_t *host, const char *extension_id) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self || !extension_id) {
        return nullptr;
    }
    if (std::strcmp(extension_id, CLAP_EXT_LOG) == 0) {
        return &self->host_log;
    }
    if (std::strcmp(extension_id, CLAP_EXT_THREAD_CHECK) == 0) {
        return &self->host_thread_check;
    }
    if (std::strcmp(extension_id, CLAP_EXT_PARAMS) == 0) {
        return &self->host_params;
    }
    if (std::strcmp(extension_id, CLAP_EXT_AUDIO_PORTS) == 0) {
        return &self->host_audio_ports;
    }
    if (std::strcmp(extension_id, CLAP_EXT_NOTE_PORTS) == 0) {
        return &self->host_note_ports;
    }
    if (std::strcmp(extension_id, CLAP_EXT_LATENCY) == 0) {
        return &self->host_latency;
    }
    if (std::strcmp(extension_id, CLAP_EXT_STATE) == 0) {
        return &self->host_state;
    }
    if (std::strcmp(extension_id, CLAP_EXT_GUI) == 0) {
        return &self->host_gui;
    }
    if (std::strcmp(extension_id, CLAP_EXT_TIMER_SUPPORT) == 0) {
        return &self->host_timer_support;
    }
#if !defined(_WIN32)
    if (std::strcmp(extension_id, CLAP_EXT_POSIX_FD_SUPPORT) == 0) {
        return &self->host_posix_fd_support;
    }
#endif
    return nullptr;
}

void CLAP_ABI ClapInstance::host_request_restart(const clap_host_t *host) {
    if (auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr)) {
        self->restart_requested.store(true, std::memory_order_relaxed);
    }
}

void CLAP_ABI ClapInstance::host_request_process(const clap_host_t *) {
}

void CLAP_ABI ClapInstance::host_request_callback(const clap_host_t *host) {
    if (auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr)) {
        self->callback_requested.store(true, std::memory_order_relaxed);
    }
}

void CLAP_ABI ClapInstance::host_log_fn(const clap_host_t *, clap_log_severity severity, const char *msg) {
    if (!msg) {
        return;
    }
    if (severity >= CLAP_LOG_WARNING) {
        std::fprintf(stderr, "clap-plugin [%d]: %s\n", static_cast<int>(severity), msg);
    }
}

bool CLAP_ABI ClapInstance::host_is_main_thread(const clap_host_t *host) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self) {
        return false;
    }
    const auto tid = std::this_thread::get_id();
    std::lock_guard<std::mutex> lock(self->thread_id_mutex);
    if (self->in_audio_process.load(std::memory_order_acquire) && tid == self->audio_thread_id) {
        return false;
    }
    return tid == self->main_thread_id;
}

bool CLAP_ABI ClapInstance::host_is_audio_thread(const clap_host_t *host) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self) {
        return false;
    }
    if (!self->in_audio_process.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(self->thread_id_mutex);
    return std::this_thread::get_id() == self->audio_thread_id;
}

void CLAP_ABI ClapInstance::host_params_rescan(const clap_host_t *host, clap_param_rescan_flags flags) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self) {
        return;
    }
    if ((flags & CLAP_PARAM_RESCAN_VALUES) != 0u || (flags & CLAP_PARAM_RESCAN_ALL) != 0u) {
        self->params_rescan_values_requested.store(true, std::memory_order_relaxed);
    }
}

void CLAP_ABI ClapInstance::host_params_clear(const clap_host_t *, clap_id, clap_param_clear_flags) {
}

void CLAP_ABI ClapInstance::host_params_request_flush(const clap_host_t *host) {
    if (auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr)) {
        self->params_flush_requested.store(true, std::memory_order_relaxed);
    }
}

bool CLAP_ABI ClapInstance::host_audio_ports_is_rescan_supported(const clap_host_t *, uint32_t) {
    return false;
}

void CLAP_ABI ClapInstance::host_audio_ports_rescan(const clap_host_t *, uint32_t) {
}

uint32_t CLAP_ABI ClapInstance::host_note_ports_supported_dialects(const clap_host_t *) {
    return CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
}

void CLAP_ABI ClapInstance::host_note_ports_rescan(const clap_host_t *, uint32_t) {
}

void CLAP_ABI ClapInstance::host_latency_changed(const clap_host_t *) {
}

void CLAP_ABI ClapInstance::host_state_mark_dirty(const clap_host_t *) {
}

void CLAP_ABI ClapInstance::host_gui_resize_hints_changed(const clap_host_t *) {
}

bool CLAP_ABI ClapInstance::host_gui_request_resize(const clap_host_t *host, uint32_t width, uint32_t height) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self || width == 0u || height == 0u) {
        return false;
    }
    if (self->ui_callbacks.request_resize) {
        return self->ui_callbacks.request_resize(self->ui_callbacks.host_data, static_cast<int32_t>(width),
                                                 static_cast<int32_t>(height)) != 0;
    }
    return false;
}

bool CLAP_ABI ClapInstance::host_gui_request_show(const clap_host_t *) {
    return true;
}

bool CLAP_ABI ClapInstance::host_gui_request_hide(const clap_host_t *host) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self) {
        return false;
    }
    if (self->ui_callbacks.request_close) {
        self->ui_callbacks.request_close(self->ui_callbacks.host_data);
        return true;
    }
    return false;
}

void CLAP_ABI ClapInstance::host_gui_closed(const clap_host_t *host, bool was_destroyed) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self) {
        return;
    }
    if (was_destroyed) {
        self->ui_open = false;
    }
    if (self->ui_callbacks.request_close) {
        self->ui_callbacks.request_close(self->ui_callbacks.host_data);
    }
}

bool CLAP_ABI ClapInstance::host_timer_register(const clap_host_t *host, uint32_t period_ms, clap_id *timer_id) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self || !timer_id) {
        return false;
    }
    const uint32_t clamped_ms = period_ms < 1u ? 1u : period_ms;
    std::lock_guard<std::mutex> lock(self->timers_mutex);
    const clap_id id = self->next_timer_id++;
    HostTimer timer{};
    timer.id = id;
    timer.period_ms = clamped_ms;
    timer.next_fire = std::chrono::steady_clock::now() + std::chrono::milliseconds(clamped_ms);
    self->host_timers.push_back(timer);
    *timer_id = id;
    return true;
}

bool CLAP_ABI ClapInstance::host_timer_unregister(const clap_host_t *host, clap_id timer_id) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self) {
        return false;
    }
    std::lock_guard<std::mutex> lock(self->timers_mutex);
    auto it = std::find_if(self->host_timers.begin(), self->host_timers.end(),
                           [timer_id](const HostTimer &t) { return t.id == timer_id; });
    if (it == self->host_timers.end()) {
        return false;
    }
    self->host_timers.erase(it);
    return true;
}

#if !defined(_WIN32)
bool CLAP_ABI ClapInstance::host_posix_fd_register(const clap_host_t *host, int fd, clap_posix_fd_flags_t flags) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self || fd < 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(self->fds_mutex);
    for (auto &entry : self->host_fds) {
        if (entry.fd == fd) {
            entry.flags = flags;
            return true;
        }
    }
    self->host_fds.push_back(HostPosixFd{fd, flags});
    return true;
}

bool CLAP_ABI ClapInstance::host_posix_fd_modify(const clap_host_t *host, int fd, clap_posix_fd_flags_t flags) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self || fd < 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(self->fds_mutex);
    for (auto &entry : self->host_fds) {
        if (entry.fd == fd) {
            entry.flags = flags;
            return true;
        }
    }
    return false;
}

bool CLAP_ABI ClapInstance::host_posix_fd_unregister(const clap_host_t *host, int fd) {
    auto *self = static_cast<ClapInstance *>(host ? host->host_data : nullptr);
    if (!self) {
        return false;
    }
    std::lock_guard<std::mutex> lock(self->fds_mutex);
    auto it = std::find_if(self->host_fds.begin(), self->host_fds.end(),
                           [fd](const HostPosixFd &entry) { return entry.fd == fd; });
    if (it == self->host_fds.end()) {
        return false;
    }
    self->host_fds.erase(it);
    return true;
}
#endif

uint32_t CLAP_ABI ClapInstance::in_events_size(const clap_input_events_t *list) {
    auto *self = static_cast<const ClapInstance *>(list ? list->ctx : nullptr);
    return self ? static_cast<uint32_t>(self->process_in_events.size()) : 0u;
}

const clap_event_header_t *CLAP_ABI ClapInstance::in_events_get(const clap_input_events_t *list, uint32_t index) {
    auto *self = static_cast<const ClapInstance *>(list ? list->ctx : nullptr);
    if (!self || index >= self->process_in_events.size()) {
        return nullptr;
    }
    return &self->process_in_events[index].header;
}

bool CLAP_ABI ClapInstance::out_events_try_push(const clap_output_events_t *list, const clap_event_header_t *event) {
    auto *self = static_cast<ClapInstance *>(list ? list->ctx : nullptr);
    if (!self || !event) {
        return false;
    }
    self->handle_output_event(event);
    return true;
}

void ClapInstance::handle_output_event(const clap_event_header_t *event) {
    if (event->space_id != CLAP_CORE_EVENT_SPACE_ID) {
        return;
    }

    if (event->type == CLAP_EVENT_PARAM_VALUE) {
        const auto *ev = reinterpret_cast<const clap_event_param_value_t *>(event);
        auto in_it = input_param_by_id.find(ev->param_id);
        if (in_it != input_param_by_id.end()) {
            input_params[in_it->second].value.store(static_cast<float>(ev->value), std::memory_order_relaxed);
        }
        auto out_it = output_param_by_id.find(ev->param_id);
        if (out_it != output_param_by_id.end()) {
            output_params[out_it->second].value.store(static_cast<float>(ev->value), std::memory_order_relaxed);
        }
        return;
    }

    if (event->type == CLAP_EVENT_MIDI) {
        const auto *ev = reinterpret_cast<const clap_event_midi_t *>(event);
        std::lock_guard<std::mutex> lock(midi_out_mutex);
        if (ev->port_index < midi_out_queues.size()) {
            AudioPluginHostMidiEvent out_ev{};
            out_ev.frame = static_cast<int32_t>(ev->header.time);
            out_ev.data[0] = ev->data[0];
            out_ev.data[1] = ev->data[1];
            out_ev.data[2] = ev->data[2];
            out_ev.size = 3;
            midi_out_queues[ev->port_index].push(out_ev);
        }
        return;
    }

    if (event->type == CLAP_EVENT_NOTE_ON || event->type == CLAP_EVENT_NOTE_OFF) {
        const auto *ev = reinterpret_cast<const clap_event_note_t *>(event);
        if (ev->port_index < 0 || ev->key < 0 || ev->key > 127) {
            return;
        }
        const uint8_t ch = (ev->channel >= 0 && ev->channel < 16) ? static_cast<uint8_t>(ev->channel) : 0u;
        const uint8_t status =
            (event->type == CLAP_EVENT_NOTE_ON) ? static_cast<uint8_t>(0x90u | ch) : static_cast<uint8_t>(0x80u | ch);
        const int vel_int = std::clamp(static_cast<int>(std::lrint(ev->velocity * 127.0)), 0, 127);

        std::lock_guard<std::mutex> lock(midi_out_mutex);
        if (static_cast<size_t>(ev->port_index) < midi_out_queues.size()) {
            AudioPluginHostMidiEvent out_ev{};
            out_ev.frame = static_cast<int32_t>(ev->header.time);
            out_ev.data[0] = status;
            out_ev.data[1] = static_cast<uint8_t>(ev->key & 0x7F);
            out_ev.data[2] = static_cast<uint8_t>(vel_int & 0x7F);
            out_ev.size = 3;
            midi_out_queues[static_cast<size_t>(ev->port_index)].push(out_ev);
        }
    }
}

void ClapInstance::unload_plugin() {
    close_ui();
    deactivate();
    if (plugin != nullptr) {
        if (plugin->destroy != nullptr) {
            set_main_thread_to_current();
            plugin->destroy(plugin);
        }
        plugin = nullptr;
    }
    audio_ports_ext = nullptr;
    note_ports_ext = nullptr;
    params_ext = nullptr;
    state_ext = nullptr;
    gui_ext = nullptr;
    timer_support_ext = nullptr;
    posix_fd_support_ext = nullptr;
    {
        std::lock_guard<std::mutex> lock(timers_mutex);
        host_timers.clear();
    }
    {
        std::lock_guard<std::mutex> lock(fds_mutex);
        host_fds.clear();
    }
    module.reset();
    loaded = false;

    in_audio_ports.clear();
    out_audio_ports.clear();
    total_in_channels = 0;
    total_out_channels = 0;
    in_channel_buffers.clear();
    out_channel_buffers.clear();
    in_channel_ptrs.clear();
    out_channel_ptrs.clear();
    in_clap_buffers.clear();
    out_clap_buffers.clear();

    in_note_ports.clear();
    out_note_ports.clear();
    midi_in_queues.clear();
    midi_out_queues.clear();

    input_params.clear();
    output_params.clear();
    input_param_by_id.clear();
    output_param_by_id.clear();
    pending_param_changes.clear();
}

bool ClapInstance::load_plugin(const std::string &uri) {
    unload_plugin();
    set_main_thread_to_current();

    std::string bundle_path;
    std::string target_id;
    if (!resolve_clap_uri(search_path, uri, bundle_path, target_id)) {
        std::fprintf(stderr, "clap-host: invalid or unresolved CLAP URI '%s'\n", uri.c_str());
        return false;
    }

    module = ClapModule::acquire(bundle_path);
    if (!module) {
        return false;
    }

    const clap_plugin_factory_t *factory = module->get_plugin_factory();
    if (factory == nullptr || factory->get_plugin_count == nullptr || factory->get_plugin_descriptor == nullptr ||
        factory->create_plugin == nullptr) {
        std::fprintf(stderr, "clap-host: '%s' does not provide a valid CLAP plugin factory\n", bundle_path.c_str());
        unload_plugin();
        return false;
    }

    const clap_plugin_descriptor_t *matched_desc = nullptr;
    const uint32_t count = factory->get_plugin_count(factory);
    for (uint32_t i = 0; i < count; ++i) {
        const clap_plugin_descriptor_t *desc = factory->get_plugin_descriptor(factory, i);
        if (desc == nullptr || desc->id == nullptr) {
            continue;
        }
        if (target_id.empty() || target_id == desc->id) {
            matched_desc = desc;
            break;
        }
    }

    if (matched_desc == nullptr) {
        std::fprintf(stderr, "clap-host: plugin id '%s' not found in '%s'\n", target_id.c_str(), bundle_path.c_str());
        unload_plugin();
        return false;
    }

    plugin_id = matched_desc->id;
    plugin_name = (matched_desc->name && matched_desc->name[0] != '\0') ? matched_desc->name : matched_desc->id;
    plugin_vendor = matched_desc->vendor ? matched_desc->vendor : "";
    plugin_version = matched_desc->version ? matched_desc->version : "";
    loaded_uri = uri;

    plugin = factory->create_plugin(factory, &host, matched_desc->id);
    if (plugin == nullptr) {
        std::fprintf(stderr, "clap-host: failed to create plugin '%s'\n", matched_desc->id);
        unload_plugin();
        return false;
    }

    if (plugin->init == nullptr || !plugin->init(plugin)) {
        std::fprintf(stderr, "clap-host: plugin->init() failed for '%s'\n", matched_desc->id);
        unload_plugin();
        return false;
    }

    if (plugin->get_extension != nullptr) {
        audio_ports_ext =
            static_cast<const clap_plugin_audio_ports_t *>(plugin->get_extension(plugin, CLAP_EXT_AUDIO_PORTS));
        note_ports_ext =
            static_cast<const clap_plugin_note_ports_t *>(plugin->get_extension(plugin, CLAP_EXT_NOTE_PORTS));
        params_ext = static_cast<const clap_plugin_params_t *>(plugin->get_extension(plugin, CLAP_EXT_PARAMS));
        state_ext = static_cast<const clap_plugin_state_t *>(plugin->get_extension(plugin, CLAP_EXT_STATE));
        gui_ext = static_cast<const clap_plugin_gui_t *>(plugin->get_extension(plugin, CLAP_EXT_GUI));
        timer_support_ext =
            static_cast<const clap_plugin_timer_support_t *>(plugin->get_extension(plugin, CLAP_EXT_TIMER_SUPPORT));
        posix_fd_support_ext = static_cast<const clap_plugin_posix_fd_support_t *>(
            plugin->get_extension(plugin, CLAP_EXT_POSIX_FD_SUPPORT));
    }

    query_audio_ports();
    query_note_ports();
    query_parameters();

    loaded = true;
    return true;
}

void ClapInstance::query_audio_ports() {
    in_audio_ports.clear();
    out_audio_ports.clear();
    total_in_channels = 0;
    total_out_channels = 0;

    if (audio_ports_ext == nullptr || audio_ports_ext->count == nullptr || audio_ports_ext->get == nullptr) {
        return;
    }

    const uint32_t in_count = audio_ports_ext->count(plugin, true);
    for (uint32_t i = 0; i < in_count; ++i) {
        clap_audio_port_info_t info{};
        if (!audio_ports_ext->get(plugin, i, true, &info)) {
            continue;
        }
        AudioPortInfo port;
        port.channel_count = info.channel_count;
        port.channel_offset = total_in_channels;
        port.name = info.name;
        total_in_channels += static_cast<int32_t>(info.channel_count);
        in_audio_ports.push_back(std::move(port));
    }

    const uint32_t out_count = audio_ports_ext->count(plugin, false);
    for (uint32_t i = 0; i < out_count; ++i) {
        clap_audio_port_info_t info{};
        if (!audio_ports_ext->get(plugin, i, false, &info)) {
            continue;
        }
        AudioPortInfo port;
        port.channel_count = info.channel_count;
        port.channel_offset = total_out_channels;
        port.name = info.name;
        total_out_channels += static_cast<int32_t>(info.channel_count);
        out_audio_ports.push_back(std::move(port));
    }
}

void ClapInstance::query_note_ports() {
    in_note_ports.clear();
    out_note_ports.clear();

    if (note_ports_ext != nullptr && note_ports_ext->count != nullptr && note_ports_ext->get != nullptr) {
        const uint32_t in_count = note_ports_ext->count(plugin, true);
        for (uint32_t i = 0; i < in_count; ++i) {
            clap_note_port_info_t info{};
            if (!note_ports_ext->get(plugin, i, true, &info)) {
                continue;
            }
            NotePortInfo port;
            port.supported_dialects = info.supported_dialects;
            port.preferred_dialect = info.preferred_dialect;
            port.name = info.name;
            in_note_ports.push_back(std::move(port));
        }

        const uint32_t out_count = note_ports_ext->count(plugin, false);
        for (uint32_t i = 0; i < out_count; ++i) {
            clap_note_port_info_t info{};
            if (!note_ports_ext->get(plugin, i, false, &info)) {
                continue;
            }
            NotePortInfo port;
            port.supported_dialects = info.supported_dialects;
            port.preferred_dialect = info.preferred_dialect;
            port.name = info.name;
            out_note_ports.push_back(std::move(port));
        }
    }

    {
        std::lock_guard<std::mutex> lock(midi_in_mutex);
        midi_in_queues.assign(in_note_ports.size(), {});
    }
    {
        std::lock_guard<std::mutex> lock(midi_out_mutex);
        midi_out_queues.clear();
        midi_out_queues.resize(out_note_ports.size());
    }
}

void ClapInstance::query_parameters() {
    input_params.clear();
    output_params.clear();
    input_param_by_id.clear();
    output_param_by_id.clear();

    if (params_ext == nullptr || params_ext->count == nullptr || params_ext->get_info == nullptr) {
        return;
    }

    std::unordered_set<std::string> used_input_symbols;
    std::unordered_set<std::string> used_output_symbols;

    const uint32_t count = params_ext->count(plugin);
    for (uint32_t i = 0; i < count; ++i) {
        clap_param_info_t info{};
        if (!params_ext->get_info(plugin, i, &info)) {
            continue;
        }

        ParamEntry entry;
        entry.id = info.id;
        entry.cookie = info.cookie;
        entry.name = info.name[0] != '\0' ? info.name : ("Param " + std::to_string(info.id));
        entry.module = info.module;
        entry.min_value = info.min_value;
        entry.max_value = info.max_value;
        entry.default_value = info.default_value;

        uint32_t flags = AUDIO_PLUGIN_HOST_PARAM_FLAG_NONE;
        if (info.flags & CLAP_PARAM_IS_STEPPED) {
            flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_STEPPED;
        }
        if (info.flags & CLAP_PARAM_IS_PERIODIC) {
            flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_WRAP_AROUND;
        }
        if (info.flags & CLAP_PARAM_IS_HIDDEN) {
            flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_HIDDEN;
        }
        if (info.flags & CLAP_PARAM_IS_READONLY) {
            flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_READ_ONLY;
        }
        if (info.flags & CLAP_PARAM_IS_BYPASS) {
            flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_BYPASS;
        }
        if (info.flags & CLAP_PARAM_IS_AUTOMATABLE) {
            flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_AUTOMATABLE;
        }
        if (info.flags & CLAP_PARAM_IS_ENUM) {
            flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_ENUMERATION | AUDIO_PLUGIN_HOST_PARAM_FLAG_STEPPED;
        }

        const bool is_stepped = (flags & AUDIO_PLUGIN_HOST_PARAM_FLAG_STEPPED) != 0u;
        const bool is_enum = (flags & AUDIO_PLUGIN_HOST_PARAM_FLAG_ENUMERATION) != 0u;
        if (is_stepped) {
            const long long range = std::llround(info.max_value - info.min_value);
            if (range == 1 && !is_enum && info.min_value == 0.0 && info.max_value == 1.0) {
                flags |= AUDIO_PLUGIN_HOST_PARAM_FLAG_TOGGLE;
                entry.step_count = 1;
            } else if (range > 0 && range <= 1000000) {
                entry.step_count = static_cast<int32_t>(range);
            }
        }

        if (is_enum) {
            const long long lo = std::llround(info.min_value);
            const long long hi = std::llround(info.max_value);
            if (hi >= lo && (hi - lo) <= 255) {
                for (long long v = lo; v <= hi; ++v) {
                    char text_buf[256];
                    text_buf[0] = '\0';
                    std::string label;
                    if (params_ext->value_to_text != nullptr &&
                        params_ext->value_to_text(plugin, info.id, static_cast<double>(v), text_buf,
                                                  sizeof(text_buf)) &&
                        text_buf[0] != '\0') {
                        label = text_buf;
                    } else {
                        label = std::to_string(v);
                    }
                    entry.choices.emplace_back(std::move(label), static_cast<float>(v));
                }
            }
        }

        entry.flags = flags;

        double current_val = info.default_value;
        if (params_ext->get_value != nullptr) {
            double queried = 0.0;
            if (params_ext->get_value(plugin, info.id, &queried)) {
                current_val = queried;
            }
        }
        entry.value.store(static_cast<float>(current_val), std::memory_order_relaxed);

        if (flags & AUDIO_PLUGIN_HOST_PARAM_FLAG_READ_ONLY) {
            entry.symbol = make_param_symbol(entry.name, entry.id, used_output_symbols);
            output_param_by_id[entry.id] = output_params.size();
            output_params.push_back(std::move(entry));
        } else {
            entry.symbol = make_param_symbol(entry.name, entry.id, used_input_symbols);
            input_param_by_id[entry.id] = input_params.size();
            input_params.push_back(std::move(entry));
        }
    }
}

bool ClapInstance::prepare(int32_t frames) {
    if (!loaded || frames <= 0) {
        return false;
    }

    max_frames = frames;

    in_channel_buffers.assign(static_cast<size_t>(total_in_channels),
                              std::vector<float>(static_cast<size_t>(max_frames), 0.0f));
    out_channel_buffers.assign(static_cast<size_t>(total_out_channels),
                               std::vector<float>(static_cast<size_t>(max_frames), 0.0f));

    in_channel_ptrs.resize(static_cast<size_t>(total_in_channels));
    for (int32_t ch = 0; ch < total_in_channels; ++ch) {
        in_channel_ptrs[static_cast<size_t>(ch)] = in_channel_buffers[static_cast<size_t>(ch)].data();
    }

    out_channel_ptrs.resize(static_cast<size_t>(total_out_channels));
    for (int32_t ch = 0; ch < total_out_channels; ++ch) {
        out_channel_ptrs[static_cast<size_t>(ch)] = out_channel_buffers[static_cast<size_t>(ch)].data();
    }

    in_clap_buffers.resize(in_audio_ports.size());
    for (size_t i = 0; i < in_audio_ports.size(); ++i) {
        clap_audio_buffer_t buf{};
        buf.data32 = in_audio_ports[i].channel_count > 0
                         ? &in_channel_ptrs[static_cast<size_t>(in_audio_ports[i].channel_offset)]
                         : nullptr;
        buf.data64 = nullptr;
        buf.channel_count = in_audio_ports[i].channel_count;
        buf.latency = 0;
        buf.constant_mask = 0;
        in_clap_buffers[i] = buf;
    }

    out_clap_buffers.resize(out_audio_ports.size());
    for (size_t i = 0; i < out_audio_ports.size(); ++i) {
        clap_audio_buffer_t buf{};
        buf.data32 = out_audio_ports[i].channel_count > 0
                         ? &out_channel_ptrs[static_cast<size_t>(out_audio_ports[i].channel_offset)]
                         : nullptr;
        buf.data64 = nullptr;
        buf.channel_count = out_audio_ports[i].channel_count;
        buf.latency = 0;
        buf.constant_mask = 0;
        out_clap_buffers[i] = buf;
    }

    return true;
}

bool ClapInstance::activate() {
    if (!loaded || plugin == nullptr || plugin->activate == nullptr) {
        return false;
    }
    if (active) {
        return true;
    }
    if (in_channel_buffers.size() != static_cast<size_t>(total_in_channels) ||
        out_channel_buffers.size() != static_cast<size_t>(total_out_channels)) {
        if (!prepare(max_frames)) {
            return false;
        }
    }

    set_main_thread_to_current();
    if (!plugin->activate(plugin, sample_rate, 1u, static_cast<uint32_t>(max_frames))) {
        std::fprintf(stderr, "clap-host: plugin->activate() failed for '%s'\n", plugin_id.c_str());
        return false;
    }

    active = true;
    processing_started = false;
    steady_time = 0;
    return true;
}

void ClapInstance::deactivate() {
    if (!active || plugin == nullptr) {
        return;
    }
    if (processing_started && plugin->stop_processing != nullptr) {
        {
            std::lock_guard<std::mutex> lock(thread_id_mutex);
            audio_thread_id = std::this_thread::get_id();
        }
        in_audio_process.store(true, std::memory_order_release);
        plugin->stop_processing(plugin);
        in_audio_process.store(false, std::memory_order_release);
        processing_started = false;
    }
    if (plugin->deactivate != nullptr) {
        set_main_thread_to_current();
        plugin->deactivate(plugin);
    }
    active = false;
}

int ClapInstance::perform(int32_t frames) {
    if (!active || plugin == nullptr || plugin->process == nullptr || frames <= 0 || frames > max_frames) {
        return 0;
    }

    // Clear output buffers before processing
    for (auto &buf : out_channel_buffers) {
        std::memset(buf.data(), 0, static_cast<size_t>(frames) * sizeof(float));
    }

    // Build sorted per-block CLAP input events (parameter updates + MIDI/note events)
    process_in_events.clear();

    {
        std::lock_guard<std::mutex> lock(param_mutex);
        for (const auto &chg : pending_param_changes) {
            ClapEventStorage storage{};
            storage.param_value.header.size = sizeof(clap_event_param_value_t);
            storage.param_value.header.time = 0;
            storage.param_value.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
            storage.param_value.header.type = CLAP_EVENT_PARAM_VALUE;
            storage.param_value.header.flags = 0;
            storage.param_value.param_id = chg.id;
            storage.param_value.cookie = chg.cookie;
            storage.param_value.note_id = -1;
            storage.param_value.port_index = -1;
            storage.param_value.channel = -1;
            storage.param_value.key = -1;
            storage.param_value.value = chg.value;
            process_in_events.push_back(storage);
        }
        pending_param_changes.clear();
    }

    {
        std::lock_guard<std::mutex> lock(midi_in_mutex);
        for (size_t bus = 0; bus < midi_in_queues.size(); ++bus) {
            auto &queue = midi_in_queues[bus];
            if (queue.empty()) {
                continue;
            }
            const auto &port = in_note_ports[bus];
            const bool supports_clap = (port.supported_dialects & CLAP_NOTE_DIALECT_CLAP) != 0u;
            const bool supports_midi = (port.supported_dialects & CLAP_NOTE_DIALECT_MIDI) != 0u;
            const bool prefer_midi =
                (port.preferred_dialect == CLAP_NOTE_DIALECT_MIDI) || (!supports_clap && supports_midi);

            for (const auto &ev : queue) {
                const uint32_t sample_time =
                    static_cast<uint32_t>(std::clamp(ev.frame, static_cast<int32_t>(0), frames - 1));
                const uint8_t status_type = ev.data[0] & 0xF0u;
                const uint8_t channel = ev.data[0] & 0x0Fu;
                const bool is_note_on = (ev.size >= 3 && status_type == 0x90u && (ev.data[2] & 0x7Fu) > 0u);
                const bool is_note_off =
                    (ev.size >= 2 && (status_type == 0x80u || (status_type == 0x90u && (ev.data[2] & 0x7Fu) == 0u)));

                if (!prefer_midi && supports_clap && (is_note_on || is_note_off)) {
                    ClapEventStorage storage{};
                    storage.note.header.size = sizeof(clap_event_note_t);
                    storage.note.header.time = sample_time;
                    storage.note.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                    storage.note.header.type = is_note_on ? CLAP_EVENT_NOTE_ON : CLAP_EVENT_NOTE_OFF;
                    storage.note.header.flags = 0;
                    storage.note.note_id = -1;
                    storage.note.port_index = static_cast<int16_t>(bus);
                    storage.note.channel = static_cast<int16_t>(channel);
                    storage.note.key = static_cast<int16_t>(ev.data[1] & 0x7Fu);
                    storage.note.velocity =
                        is_note_on ? static_cast<double>(ev.data[2] & 0x7Fu) / 127.0
                                   : (status_type == 0x80u ? static_cast<double>(ev.data[2] & 0x7Fu) / 127.0 : 0.0);
                    process_in_events.push_back(storage);
                } else if (supports_midi || !supports_clap) {
                    ClapEventStorage storage{};
                    storage.midi.header.size = sizeof(clap_event_midi_t);
                    storage.midi.header.time = sample_time;
                    storage.midi.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                    storage.midi.header.type = CLAP_EVENT_MIDI;
                    storage.midi.header.flags = 0;
                    storage.midi.port_index = static_cast<uint16_t>(bus);
                    storage.midi.data[0] = ev.data[0];
                    storage.midi.data[1] = ev.data[1];
                    storage.midi.data[2] = ev.data[2];
                    process_in_events.push_back(storage);
                }
            }
            queue.clear();
        }
    }

    if (process_in_events.size() > 1) {
        std::stable_sort(
            process_in_events.begin(), process_in_events.end(),
            [](const ClapEventStorage &a, const ClapEventStorage &b) { return a.header.time < b.header.time; });
    }

    clap_input_events_t in_events{};
    in_events.ctx = this;
    in_events.size = in_events_size;
    in_events.get = in_events_get;

    clap_output_events_t out_events{};
    out_events.ctx = this;
    out_events.try_push = out_events_try_push;

    clap_event_transport_t transport{};
    transport.header.size = sizeof(clap_event_transport_t);
    transport.header.time = 0;
    transport.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
    transport.header.type = CLAP_EVENT_TRANSPORT;
    transport.header.flags = 0;
    transport.flags = CLAP_TRANSPORT_HAS_TEMPO | CLAP_TRANSPORT_HAS_TIME_SIGNATURE | CLAP_TRANSPORT_IS_PLAYING;
    transport.tempo = 120.0;
    transport.tsig_num = 4;
    transport.tsig_denom = 4;

    clap_process_t process{};
    process.steady_time = steady_time;
    process.frames_count = static_cast<uint32_t>(frames);
    process.transport = &transport;
    process.audio_inputs = in_clap_buffers.empty() ? nullptr : in_clap_buffers.data();
    process.audio_outputs = out_clap_buffers.empty() ? nullptr : out_clap_buffers.data();
    process.audio_inputs_count = static_cast<uint32_t>(in_clap_buffers.size());
    process.audio_outputs_count = static_cast<uint32_t>(out_clap_buffers.size());
    process.in_events = &in_events;
    process.out_events = &out_events;

    {
        std::lock_guard<std::mutex> lock(thread_id_mutex);
        audio_thread_id = std::this_thread::get_id();
    }
    in_audio_process.store(true, std::memory_order_release);

    if (!processing_started) {
        if (plugin->start_processing != nullptr && !plugin->start_processing(plugin)) {
            in_audio_process.store(false, std::memory_order_release);
            return 0;
        }
        processing_started = true;
    }

    const clap_process_status status = plugin->process(plugin, &process);
    in_audio_process.store(false, std::memory_order_release);

    steady_time += frames;

    if (status == CLAP_PROCESS_ERROR) {
        return 0;
    }

    // Service deferred main-thread callback if called on the main thread (e.g. CLI rendering)
    bool is_main = false;
    {
        std::lock_guard<std::mutex> lock(thread_id_mutex);
        is_main = (std::this_thread::get_id() == main_thread_id);
    }
    if (is_main && callback_requested.exchange(false, std::memory_order_acq_rel)) {
        if (plugin->on_main_thread != nullptr) {
            plugin->on_main_thread(plugin);
        }
    }

    return frames;
}

float *ClapInstance::get_input_channel_buffer(int32_t channel) {
    if (channel < 0 || static_cast<size_t>(channel) >= in_channel_buffers.size()) {
        return nullptr;
    }
    return in_channel_buffers[static_cast<size_t>(channel)].data();
}

float *ClapInstance::get_output_channel_buffer(int32_t channel) {
    if (channel < 0 || static_cast<size_t>(channel) >= out_channel_buffers.size()) {
        return nullptr;
    }
    return out_channel_buffers[static_cast<size_t>(channel)].data();
}

void ClapInstance::write_midi_in(int32_t bus, const AudioPluginHostMidiEvent &event) {
    std::lock_guard<std::mutex> lock(midi_in_mutex);
    if (bus < 0 || static_cast<size_t>(bus) >= midi_in_queues.size()) {
        return;
    }
    midi_in_queues[static_cast<size_t>(bus)].push_back(event);
}

bool ClapInstance::read_midi_out(int32_t bus, AudioPluginHostMidiEvent &out_event) {
    std::lock_guard<std::mutex> lock(midi_out_mutex);
    if (bus < 0 || static_cast<size_t>(bus) >= midi_out_queues.size()) {
        return false;
    }
    auto &q = midi_out_queues[static_cast<size_t>(bus)];
    if (q.empty()) {
        return false;
    }
    out_event = q.front();
    q.pop();
    return true;
}

bool ClapInstance::get_input_parameter_info(int32_t index, AudioPluginHostParamInfo *out_info) const {
    if (!out_info || index < 0 || static_cast<size_t>(index) >= input_params.size()) {
        return false;
    }
    const auto &p = input_params[static_cast<size_t>(index)];
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    out_info->id = p.id;
    out_info->symbol = dup_cstr(p.symbol);
    out_info->name = dup_cstr(p.name);
    out_info->module = dup_cstr(p.module);
    out_info->unit = dup_cstr("");
    out_info->min_value = static_cast<float>(p.min_value);
    out_info->max_value = static_cast<float>(p.max_value);
    out_info->default_value = static_cast<float>(p.default_value);
    out_info->step_count = p.step_count;
    out_info->flags = p.flags;
    if (!p.choices.empty()) {
        out_info->choice_count = p.choices.size();
        out_info->choices = static_cast<AudioPluginHostParamChoice *>(
            std::calloc(p.choices.size(), sizeof(AudioPluginHostParamChoice)));
        if (out_info->choices) {
            for (size_t i = 0; i < p.choices.size(); ++i) {
                out_info->choices[i].label = dup_cstr(p.choices[i].first);
                out_info->choices[i].value = p.choices[i].second;
            }
        }
    }
    return true;
}

bool ClapInstance::get_output_parameter_info(int32_t index, AudioPluginHostParamInfo *out_info) const {
    if (!out_info || index < 0 || static_cast<size_t>(index) >= output_params.size()) {
        return false;
    }
    const auto &p = output_params[static_cast<size_t>(index)];
    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    out_info->id = p.id;
    out_info->symbol = dup_cstr(p.symbol);
    out_info->name = dup_cstr(p.name);
    out_info->module = dup_cstr(p.module);
    out_info->unit = dup_cstr("");
    out_info->min_value = static_cast<float>(p.min_value);
    out_info->max_value = static_cast<float>(p.max_value);
    out_info->default_value = static_cast<float>(p.default_value);
    out_info->step_count = p.step_count;
    out_info->flags = p.flags;
    return true;
}

void ClapInstance::free_parameter_info(AudioPluginHostParamInfo *info) {
    if (!info) {
        return;
    }
    std::free(const_cast<char *>(info->symbol));
    std::free(const_cast<char *>(info->name));
    std::free(const_cast<char *>(info->module));
    std::free(const_cast<char *>(info->unit));
    if (info->choices) {
        for (size_t i = 0; i < info->choice_count; ++i) {
            std::free(const_cast<char *>(info->choices[i].label));
        }
        std::free(info->choices);
    }
    std::memset(info, 0, sizeof(*info));
}

float ClapInstance::get_input_parameter_value(int32_t index) const {
    if (index < 0 || static_cast<size_t>(index) >= input_params.size()) {
        return 0.0f;
    }
    return input_params[static_cast<size_t>(index)].value.load(std::memory_order_relaxed);
}

void ClapInstance::set_input_parameter_value(int32_t index, float value) {
    if (index < 0 || static_cast<size_t>(index) >= input_params.size()) {
        return;
    }
    auto &p = input_params[static_cast<size_t>(index)];
    double clamped = static_cast<double>(value);
    if (p.min_value <= p.max_value) {
        clamped = std::clamp(clamped, p.min_value, p.max_value);
    }
    p.value.store(static_cast<float>(clamped), std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(param_mutex);
    pending_param_changes.push_back(PendingParamChange{p.id, p.cookie, clamped});
}

float ClapInstance::get_output_parameter_value(int32_t index) const {
    if (index < 0 || static_cast<size_t>(index) >= output_params.size()) {
        return 0.0f;
    }
    return output_params[static_cast<size_t>(index)].value.load(std::memory_order_relaxed);
}

void ClapInstance::set_output_parameter_value(int32_t index, float value) {
    if (index < 0 || static_cast<size_t>(index) >= output_params.size()) {
        return;
    }
    output_params[static_cast<size_t>(index)].value.store(value, std::memory_order_relaxed);
}

void ClapInstance::dump_info() const {
    std::printf("CLAP Plugin: %s\n", plugin_name.c_str());
    std::printf("  ID: %s\n", plugin_id.c_str());
    if (!plugin_vendor.empty()) {
        std::printf("  Vendor: %s\n", plugin_vendor.c_str());
    }
    if (!plugin_version.empty()) {
        std::printf("  Version: %s\n", plugin_version.c_str());
    }
    std::printf("  Audio Input Ports: %zu (%d channels)\n", in_audio_ports.size(), total_in_channels);
    for (size_t i = 0; i < in_audio_ports.size(); ++i) {
        std::printf("    [%zu] %s (%u ch)\n", i, in_audio_ports[i].name.c_str(), in_audio_ports[i].channel_count);
    }
    std::printf("  Audio Output Ports: %zu (%d channels)\n", out_audio_ports.size(), total_out_channels);
    for (size_t i = 0; i < out_audio_ports.size(); ++i) {
        std::printf("    [%zu] %s (%u ch)\n", i, out_audio_ports[i].name.c_str(), out_audio_ports[i].channel_count);
    }
    std::printf("  Note Input Ports: %zu, Note Output Ports: %zu\n", in_note_ports.size(), out_note_ports.size());
    std::printf("  Parameters: %zu input, %zu output\n", input_params.size(), output_params.size());
}

void ClapInstance::refresh_parameter_values() {
    if (!loaded || plugin == nullptr || params_ext == nullptr || params_ext->get_value == nullptr) {
        return;
    }
    for (auto &p : input_params) {
        double val = 0.0;
        if (params_ext->get_value(plugin, p.id, &val)) {
            p.value.store(static_cast<float>(val), std::memory_order_relaxed);
        }
    }
    for (auto &p : output_params) {
        double val = 0.0;
        if (params_ext->get_value(plugin, p.id, &val)) {
            p.value.store(static_cast<float>(val), std::memory_order_relaxed);
        }
    }
}

namespace {

struct VectorOStreamCtx {
    std::vector<uint8_t> *out = nullptr;
};

int64_t CLAP_ABI vector_ostream_write(const clap_ostream_t *stream, const void *buffer, uint64_t size) {
    auto *ctx = static_cast<VectorOStreamCtx *>(stream ? stream->ctx : nullptr);
    if (!ctx || !ctx->out || (!buffer && size > 0)) {
        return -1;
    }
    if (size == 0) {
        return 0;
    }
    const auto *bytes = static_cast<const uint8_t *>(buffer);
    ctx->out->insert(ctx->out->end(), bytes, bytes + static_cast<size_t>(size));
    return static_cast<int64_t>(size);
}

struct BufferIStreamCtx {
    const uint8_t *data = nullptr;
    size_t size = 0;
    size_t offset = 0;
};

int64_t CLAP_ABI buffer_istream_read(const clap_istream_t *stream, void *buffer, uint64_t size) {
    auto *ctx = static_cast<BufferIStreamCtx *>(stream ? stream->ctx : nullptr);
    if (!ctx || (!buffer && size > 0)) {
        return -1;
    }
    if (ctx->offset >= ctx->size || size == 0) {
        return 0;
    }
    const size_t avail = ctx->size - ctx->offset;
    const size_t to_copy = static_cast<size_t>(std::min<uint64_t>(avail, size));
    std::memcpy(buffer, ctx->data + ctx->offset, to_copy);
    ctx->offset += to_copy;
    return static_cast<int64_t>(to_copy);
}

const char *resolve_clap_window_api(const char *window_api) {
    if (window_api != nullptr) {
        if (std::strcmp(window_api, "x11") == 0) {
            return CLAP_WINDOW_API_X11;
        }
        if (std::strcmp(window_api, "win32") == 0) {
            return CLAP_WINDOW_API_WIN32;
        }
        if (std::strcmp(window_api, "cocoa") == 0) {
            return CLAP_WINDOW_API_COCOA;
        }
    }
#if defined(_WIN32)
    return CLAP_WINDOW_API_WIN32;
#elif defined(__APPLE__)
    return CLAP_WINDOW_API_COCOA;
#else
    return CLAP_WINDOW_API_X11;
#endif
}

} // namespace

bool ClapInstance::get_state(std::vector<uint8_t> &out_data) {
    out_data.clear();
    if (!loaded || plugin == nullptr || state_ext == nullptr || state_ext->save == nullptr) {
        return false;
    }
    set_main_thread_to_current();

    // If audio processing is not running yet (e.g. headless/paused), flush pending parameter changes
    // into the plugin before snapshotting state so recent set_input_parameter_value() calls are captured.
    if (!processing_started && !in_audio_process.load(std::memory_order_acquire) && params_ext != nullptr &&
        params_ext->flush != nullptr) {
        std::vector<PendingParamChange> to_flush;
        {
            std::lock_guard<std::mutex> lock(param_mutex);
            to_flush.swap(pending_param_changes);
        }
        if (!to_flush.empty()) {
            process_in_events.clear();
            for (const auto &chg : to_flush) {
                ClapEventStorage storage{};
                storage.param_value.header.size = sizeof(clap_event_param_value_t);
                storage.param_value.header.time = 0;
                storage.param_value.header.space_id = CLAP_CORE_EVENT_SPACE_ID;
                storage.param_value.header.type = CLAP_EVENT_PARAM_VALUE;
                storage.param_value.header.flags = 0;
                storage.param_value.param_id = chg.id;
                storage.param_value.cookie = chg.cookie;
                storage.param_value.note_id = -1;
                storage.param_value.port_index = -1;
                storage.param_value.channel = -1;
                storage.param_value.key = -1;
                storage.param_value.value = chg.value;
                process_in_events.push_back(storage);
            }
            clap_input_events_t in_events{};
            in_events.ctx = this;
            in_events.size = in_events_size;
            in_events.get = in_events_get;
            clap_output_events_t out_events{};
            out_events.ctx = this;
            out_events.try_push = out_events_try_push;
            params_ext->flush(plugin, &in_events, &out_events);
            process_in_events.clear();
        }
    }

    VectorOStreamCtx ctx{&out_data};
    clap_ostream_t stream{};
    stream.ctx = &ctx;
    stream.write = vector_ostream_write;

    if (!state_ext->save(plugin, &stream)) {
        out_data.clear();
        return false;
    }
    return true;
}

bool ClapInstance::set_state(const uint8_t *data, size_t size) {
    if (!loaded || plugin == nullptr || state_ext == nullptr || state_ext->load == nullptr || data == nullptr ||
        size == 0) {
        return false;
    }
    set_main_thread_to_current();

    {
        std::lock_guard<std::mutex> lock(param_mutex);
        pending_param_changes.clear();
    }

    BufferIStreamCtx ctx{data, size, 0};
    clap_istream_t stream{};
    stream.ctx = &ctx;
    stream.read = buffer_istream_read;

    if (!state_ext->load(plugin, &stream)) {
        return false;
    }

    refresh_parameter_values();
    if (callback_requested.exchange(false, std::memory_order_acq_rel) && plugin->on_main_thread != nullptr) {
        plugin->on_main_thread(plugin);
    }
    return true;
}

int ClapInstance::has_ui() const {
    if (!loaded || plugin == nullptr || gui_ext == nullptr || gui_ext->is_api_supported == nullptr ||
        gui_ext->create == nullptr) {
        return AUDIO_PLUGIN_HOST_UI_NONE;
    }
    const char *api = resolve_clap_window_api(nullptr);
    if (gui_ext->is_api_supported(plugin, api, false)) {
        return AUDIO_PLUGIN_HOST_UI_EMBEDDED;
    }
    if (gui_ext->is_api_supported(plugin, api, true)) {
        return AUDIO_PLUGIN_HOST_UI_FLOATING;
    }
    return AUDIO_PLUGIN_HOST_UI_NONE;
}

bool ClapInstance::open_ui(const char *window_api, void *parent_window, const AudioPluginHostUiHostCallbacks *callbacks,
                           int32_t *out_width, int32_t *out_height, int *out_resizable) {
    if (!loaded || plugin == nullptr || gui_ext == nullptr || gui_ext->create == nullptr) {
        return false;
    }
    if (ui_open) {
        close_ui();
    }
    set_main_thread_to_current();

    const char *clap_api = resolve_clap_window_api(window_api);
    const bool floating = (parent_window == nullptr);
    if (gui_ext->is_api_supported != nullptr && !gui_ext->is_api_supported(plugin, clap_api, floating)) {
        std::fprintf(stderr, "clap-host: GUI API '%s' (floating=%d) not supported by '%s'\n", clap_api,
                     floating ? 1 : 0, plugin_name.c_str());
        return false;
    }

    if (callbacks != nullptr) {
        ui_callbacks = *callbacks;
    } else {
        std::memset(&ui_callbacks, 0, sizeof(ui_callbacks));
    }

    if (!gui_ext->create(plugin, clap_api, floating)) {
        std::fprintf(stderr, "clap-host: gui->create() failed for '%s'\n", plugin_name.c_str());
        std::memset(&ui_callbacks, 0, sizeof(ui_callbacks));
        return false;
    }

    if (gui_ext->set_scale != nullptr) {
        gui_ext->set_scale(plugin, 1.0);
    }

    uint32_t width = 640;
    uint32_t height = 480;
    if (gui_ext->get_size != nullptr) {
        uint32_t w = 0;
        uint32_t h = 0;
        if (gui_ext->get_size(plugin, &w, &h) && w > 0 && h > 0) {
            width = w;
            height = h;
        }
    }

    bool resizable = false;
    if (gui_ext->can_resize != nullptr) {
        resizable = gui_ext->can_resize(plugin);
    }

    if (!floating) {
        if (gui_ext->set_parent == nullptr) {
            if (gui_ext->destroy != nullptr) {
                gui_ext->destroy(plugin);
            }
            std::memset(&ui_callbacks, 0, sizeof(ui_callbacks));
            return false;
        }
        clap_window_t win{};
        win.api = clap_api;
        if (std::strcmp(clap_api, CLAP_WINDOW_API_X11) == 0) {
            win.x11 = static_cast<clap_xwnd>(reinterpret_cast<uintptr_t>(parent_window));
        } else if (std::strcmp(clap_api, CLAP_WINDOW_API_WIN32) == 0) {
            win.win32 = static_cast<clap_hwnd>(parent_window);
        } else if (std::strcmp(clap_api, CLAP_WINDOW_API_COCOA) == 0) {
            win.cocoa = static_cast<clap_nsview>(parent_window);
        } else {
            win.ptr = parent_window;
        }

        if (!gui_ext->set_parent(plugin, &win)) {
            std::fprintf(stderr, "clap-host: gui->set_parent() failed for '%s'\n", plugin_name.c_str());
            if (gui_ext->destroy != nullptr) {
                gui_ext->destroy(plugin);
            }
            std::memset(&ui_callbacks, 0, sizeof(ui_callbacks));
            return false;
        }
    }

    if (gui_ext->show != nullptr) {
        gui_ext->show(plugin);
    }

    // Re-query size in case set_parent/show adjusted dimensions.
    if (gui_ext->get_size != nullptr) {
        uint32_t w = 0;
        uint32_t h = 0;
        if (gui_ext->get_size(plugin, &w, &h) && w > 0 && h > 0) {
            width = w;
            height = h;
        }
    }

    ui_open = true;
    ui_is_floating = floating;

    if (out_width != nullptr) {
        *out_width = static_cast<int32_t>(width);
    }
    if (out_height != nullptr) {
        *out_height = static_cast<int32_t>(height);
    }
    if (out_resizable != nullptr) {
        *out_resizable = resizable ? 1 : 0;
    }
    return true;
}

void ClapInstance::resize_ui(int32_t width, int32_t height) {
    if (!ui_open || !loaded || plugin == nullptr || gui_ext == nullptr) {
        return;
    }
    set_main_thread_to_current();

    uint32_t w = width > 0 ? static_cast<uint32_t>(width) : 1u;
    uint32_t h = height > 0 ? static_cast<uint32_t>(height) : 1u;
    if (gui_ext->adjust_size != nullptr) {
        gui_ext->adjust_size(plugin, &w, &h);
    }
    if (gui_ext->set_size != nullptr) {
        gui_ext->set_size(plugin, w, h);
    }
}

void ClapInstance::poll_ui() {
    if (!loaded || plugin == nullptr) {
        return;
    }
    set_main_thread_to_current();

    if (callback_requested.exchange(false, std::memory_order_acq_rel) && plugin->on_main_thread != nullptr) {
        plugin->on_main_thread(plugin);
    }

    if (params_rescan_values_requested.exchange(false, std::memory_order_acq_rel)) {
        refresh_parameter_values();
    }

    if (params_flush_requested.exchange(false, std::memory_order_acq_rel) && !active && params_ext != nullptr &&
        params_ext->flush != nullptr) {
        clap_input_events_t in_events{};
        in_events.ctx = this;
        in_events.size = in_events_size;
        in_events.get = in_events_get;
        clap_output_events_t out_events{};
        out_events.ctx = this;
        out_events.try_push = out_events_try_push;
        process_in_events.clear();
        params_ext->flush(plugin, &in_events, &out_events);
    }

    // Service CLAP host timers
    if (timer_support_ext != nullptr && timer_support_ext->on_timer != nullptr) {
        const auto now = std::chrono::steady_clock::now();
        std::vector<clap_id> due_ids;
        {
            std::lock_guard<std::mutex> lock(timers_mutex);
            for (auto &t : host_timers) {
                if (now >= t.next_fire) {
                    due_ids.push_back(t.id);
                    t.next_fire = now + std::chrono::milliseconds(t.period_ms);
                }
            }
        }
        for (clap_id id : due_ids) {
            if (!ui_open && !loaded) {
                break;
            }
            timer_support_ext->on_timer(plugin, id);
        }
    }

#if !defined(_WIN32)
    // Service CLAP POSIX file descriptor notifications (e.g. X11 connection FD)
    if (posix_fd_support_ext != nullptr && posix_fd_support_ext->on_fd != nullptr) {
        std::vector<HostPosixFd> snapshot;
        {
            std::lock_guard<std::mutex> lock(fds_mutex);
            snapshot = host_fds;
        }
        if (!snapshot.empty()) {
            std::vector<struct pollfd> pfds(snapshot.size());
            for (size_t i = 0; i < snapshot.size(); ++i) {
                pfds[i].fd = snapshot[i].fd;
                pfds[i].events = 0;
                pfds[i].revents = 0;
                if (snapshot[i].flags & CLAP_POSIX_FD_READ) {
                    pfds[i].events |= POLLIN;
                }
                if (snapshot[i].flags & CLAP_POSIX_FD_WRITE) {
                    pfds[i].events |= POLLOUT;
                }
            }
            const int ready = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 0);
            if (ready > 0) {
                for (size_t i = 0; i < pfds.size(); ++i) {
                    if (pfds[i].revents == 0) {
                        continue;
                    }
                    clap_posix_fd_flags_t ev_flags = 0;
                    if (pfds[i].revents & POLLIN) {
                        ev_flags |= CLAP_POSIX_FD_READ;
                    }
                    if (pfds[i].revents & POLLOUT) {
                        ev_flags |= CLAP_POSIX_FD_WRITE;
                    }
                    if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                        ev_flags |= CLAP_POSIX_FD_ERROR;
                    }
                    if (ev_flags != 0) {
                        posix_fd_support_ext->on_fd(plugin, pfds[i].fd, ev_flags);
                    }
                }
            }
        }
    }
#endif
}

void ClapInstance::close_ui() {
    if (!ui_open) {
        return;
    }
    set_main_thread_to_current();
    ui_open = false;
    ui_is_floating = false;

    if (plugin != nullptr && gui_ext != nullptr) {
        if (gui_ext->hide != nullptr) {
            gui_ext->hide(plugin);
        }
        if (gui_ext->destroy != nullptr) {
            gui_ext->destroy(plugin);
        }
    }

    std::memset(&ui_callbacks, 0, sizeof(ui_callbacks));
    refresh_parameter_values();
}

} // namespace clap_backend
