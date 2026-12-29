#ifndef GODOT_CLAP_HOST_H
#define GODOT_CLAP_HOST_H

#include "audio_plugin_host_backend.h"

#include <clap/clap.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace clap_backend {

struct DiscoveredPlugin {
    std::string uri;
    std::string name;
};

/**
 * Reference-counted handle to a loaded .clap shared library/bundle.
 * Ensures clap_plugin_entry_t::init() and deinit() are called exactly once per
 * active bundle in the process even when multiple instances share one binary.
 */
class ClapModule {
private:
    std::string bundle_path;
    std::string binary_path;
    void *os_handle = nullptr;
    bool is_cf_bundle = false;
    const clap_plugin_entry_t *entry = nullptr;
    bool initialized = false;

public:
    ClapModule() = default;
    ~ClapModule();

    ClapModule(const ClapModule &) = delete;
    ClapModule &operator=(const ClapModule &) = delete;

    static std::shared_ptr<ClapModule> acquire(const std::string &bundle_path);

    const clap_plugin_entry_t *get_entry() const {
        return entry;
    }

    const clap_plugin_factory_t *get_plugin_factory() const;

    const std::string &get_bundle_path() const {
        return bundle_path;
    }
};

/**
 * Parse a CLAP URI of the form "clap://<plugin_id>", "<bundle_path>#<plugin_id>", or plain "<bundle_path>".
 * For portable "clap://" URIs, out_bundle_path is left empty and resolved via search paths.
 */
bool parse_clap_uri(const std::string &uri, std::string &out_bundle_path, std::string &out_plugin_id);

/**
 * Resolve a CLAP URI (portable "clap://<plugin_id>" or explicit path) to a concrete bundle path and plugin ID.
 */
bool resolve_clap_uri(const std::string &custom_search_path, const std::string &uri, std::string &out_bundle_path,
                      std::string &out_plugin_id);

/**
 * Collect CLAP search directories: custom_search_path (if set), else CLAP_PATH (if set), else default OS dirs.
 */
std::vector<std::string> get_search_directories(const std::string &custom_search_path);

/**
 * Scan search directories and enumerate all available CLAP plugins (emitting portable "clap://<id>" URIs).
 */
std::vector<DiscoveredPlugin> scan_plugins(const std::string &custom_search_path, bool include_names);

/**
 * Resolve the display name of a single CLAP plugin URI.
 */
std::string resolve_plugin_name(const std::string &custom_search_path, const std::string &uri);

/**
 * Concrete per-slot CLAP plugin host instance backing AudioPluginHostBackendInstance.
 */
class ClapInstance {
private:
    struct AudioPortInfo {
        uint32_t channel_count = 0;
        int32_t channel_offset = 0;
        std::string name;
    };

    struct NotePortInfo {
        uint32_t supported_dialects = 0;
        uint32_t preferred_dialect = 0;
        std::string name;
    };

    struct ParamEntry {
        clap_id id = CLAP_INVALID_ID;
        void *cookie = nullptr;
        std::string symbol;
        std::string name;
        std::string module;
        double min_value = 0.0;
        double max_value = 1.0;
        double default_value = 0.0;
        int32_t step_count = 0;
        uint32_t flags = AUDIO_PLUGIN_HOST_PARAM_FLAG_NONE;
        std::vector<std::pair<std::string, float>> choices;
        std::atomic<float> value{0.0f};

        ParamEntry() = default;
        ParamEntry(const ParamEntry &other)
            : id(other.id), cookie(other.cookie), symbol(other.symbol), name(other.name), module(other.module),
              min_value(other.min_value), max_value(other.max_value), default_value(other.default_value),
              step_count(other.step_count), flags(other.flags), choices(other.choices), value(other.value.load()) {
        }
    };

    struct PendingParamChange {
        clap_id id = CLAP_INVALID_ID;
        void *cookie = nullptr;
        double value = 0.0;
    };

    union ClapEventStorage {
        clap_event_header_t header;
        clap_event_note_t note;
        clap_event_midi_t midi;
        clap_event_param_value_t param_value;
    };

    double sample_rate = 48000.0;
    int32_t max_frames = 512;
    int64_t steady_time = 0;
    std::string search_path;

    std::string loaded_uri;
    std::string plugin_id;
    std::string plugin_name;
    std::string plugin_vendor;
    std::string plugin_version;

    std::shared_ptr<ClapModule> module;
    const clap_plugin_t *plugin = nullptr;
    const clap_plugin_audio_ports_t *audio_ports_ext = nullptr;
    const clap_plugin_note_ports_t *note_ports_ext = nullptr;
    const clap_plugin_params_t *params_ext = nullptr;
    const clap_plugin_state_t *state_ext = nullptr;
    const clap_plugin_gui_t *gui_ext = nullptr;
    const clap_plugin_timer_support_t *timer_support_ext = nullptr;
    const clap_plugin_posix_fd_support_t *posix_fd_support_ext = nullptr;

    clap_host_t host{};
    clap_host_log_t host_log{};
    clap_host_thread_check_t host_thread_check{};
    clap_host_params_t host_params{};
    clap_host_audio_ports_t host_audio_ports{};
    clap_host_note_ports_t host_note_ports{};
    clap_host_latency_t host_latency{};
    clap_host_state_t host_state{};
    clap_host_gui_t host_gui{};
    clap_host_timer_support_t host_timer_support{};
#if !defined(_WIN32)
    clap_host_posix_fd_support_t host_posix_fd_support{};
#endif

    struct HostTimer {
        clap_id id = CLAP_INVALID_ID;
        uint32_t period_ms = 0;
        std::chrono::steady_clock::time_point next_fire{};
    };

    struct HostPosixFd {
        int fd = -1;
        clap_posix_fd_flags_t flags = 0;
    };

    std::mutex thread_id_mutex;
    std::thread::id main_thread_id;
    std::thread::id audio_thread_id;
    std::atomic<bool> in_audio_process{false};
    std::atomic<bool> callback_requested{false};
    std::atomic<bool> restart_requested{false};
    std::atomic<bool> params_flush_requested{false};
    std::atomic<bool> params_rescan_values_requested{false};

    bool loaded = false;
    bool active = false;
    bool processing_started = false;

    bool ui_open = false;
    bool ui_is_floating = false;
    AudioPluginHostUiHostCallbacks ui_callbacks{};

    std::mutex timers_mutex;
    clap_id next_timer_id = 1;
    std::vector<HostTimer> host_timers;

    std::mutex fds_mutex;
    std::vector<HostPosixFd> host_fds;

    std::vector<AudioPortInfo> in_audio_ports;
    std::vector<AudioPortInfo> out_audio_ports;
    int32_t total_in_channels = 0;
    int32_t total_out_channels = 0;

    std::vector<std::vector<float>> in_channel_buffers;
    std::vector<std::vector<float>> out_channel_buffers;
    std::vector<float *> in_channel_ptrs;
    std::vector<float *> out_channel_ptrs;
    std::vector<clap_audio_buffer_t> in_clap_buffers;
    std::vector<clap_audio_buffer_t> out_clap_buffers;

    std::vector<NotePortInfo> in_note_ports;
    std::vector<NotePortInfo> out_note_ports;

    std::mutex midi_in_mutex;
    std::vector<std::vector<AudioPluginHostMidiEvent>> midi_in_queues;

    std::mutex midi_out_mutex;
    std::vector<std::queue<AudioPluginHostMidiEvent>> midi_out_queues;

    std::vector<ParamEntry> input_params;
    std::vector<ParamEntry> output_params;
    std::unordered_map<clap_id, size_t> input_param_by_id;
    std::unordered_map<clap_id, size_t> output_param_by_id;

    std::mutex param_mutex;
    std::vector<PendingParamChange> pending_param_changes;

    std::vector<ClapEventStorage> process_in_events;

    void init_host_structs();
    void query_audio_ports();
    void query_note_ports();
    void query_parameters();
    void refresh_parameter_values();
    void set_main_thread_to_current();
    void unload_plugin();

    void handle_output_event(const clap_event_header_t *event);

    // Static CLAP host callbacks
    static const void *CLAP_ABI host_get_extension(const clap_host_t *host, const char *extension_id);
    static void CLAP_ABI host_request_restart(const clap_host_t *host);
    static void CLAP_ABI host_request_process(const clap_host_t *host);
    static void CLAP_ABI host_request_callback(const clap_host_t *host);
    static void CLAP_ABI host_log_fn(const clap_host_t *host, clap_log_severity severity, const char *msg);
    static bool CLAP_ABI host_is_main_thread(const clap_host_t *host);
    static bool CLAP_ABI host_is_audio_thread(const clap_host_t *host);
    static void CLAP_ABI host_params_rescan(const clap_host_t *host, clap_param_rescan_flags flags);
    static void CLAP_ABI host_params_clear(const clap_host_t *host, clap_id param_id, clap_param_clear_flags flags);
    static void CLAP_ABI host_params_request_flush(const clap_host_t *host);
    static bool CLAP_ABI host_audio_ports_is_rescan_supported(const clap_host_t *host, uint32_t flag);
    static void CLAP_ABI host_audio_ports_rescan(const clap_host_t *host, uint32_t flags);
    static uint32_t CLAP_ABI host_note_ports_supported_dialects(const clap_host_t *host);
    static void CLAP_ABI host_note_ports_rescan(const clap_host_t *host, uint32_t flags);
    static void CLAP_ABI host_latency_changed(const clap_host_t *host);
    static void CLAP_ABI host_state_mark_dirty(const clap_host_t *host);
    static void CLAP_ABI host_gui_resize_hints_changed(const clap_host_t *host);
    static bool CLAP_ABI host_gui_request_resize(const clap_host_t *host, uint32_t width, uint32_t height);
    static bool CLAP_ABI host_gui_request_show(const clap_host_t *host);
    static bool CLAP_ABI host_gui_request_hide(const clap_host_t *host);
    static void CLAP_ABI host_gui_closed(const clap_host_t *host, bool was_destroyed);
    static bool CLAP_ABI host_timer_register(const clap_host_t *host, uint32_t period_ms, clap_id *timer_id);
    static bool CLAP_ABI host_timer_unregister(const clap_host_t *host, clap_id timer_id);
#if !defined(_WIN32)
    static bool CLAP_ABI host_posix_fd_register(const clap_host_t *host, int fd, clap_posix_fd_flags_t flags);
    static bool CLAP_ABI host_posix_fd_modify(const clap_host_t *host, int fd, clap_posix_fd_flags_t flags);
    static bool CLAP_ABI host_posix_fd_unregister(const clap_host_t *host, int fd);
#endif

    // Static CLAP event list callbacks
    static uint32_t CLAP_ABI in_events_size(const clap_input_events_t *list);
    static const clap_event_header_t *CLAP_ABI in_events_get(const clap_input_events_t *list, uint32_t index);
    static bool CLAP_ABI out_events_try_push(const clap_output_events_t *list, const clap_event_header_t *event);

public:
    ClapInstance(double sample_rate, int32_t block_size, std::string search_path = {});
    ~ClapInstance();

    ClapInstance(const ClapInstance &) = delete;
    ClapInstance &operator=(const ClapInstance &) = delete;

    bool load_plugin(const std::string &uri);
    bool prepare(int32_t max_frames);
    bool activate();
    void deactivate();
    int perform(int32_t frames);

    int32_t get_input_channel_count() const {
        return total_in_channels;
    }
    int32_t get_output_channel_count() const {
        return total_out_channels;
    }
    float *get_input_channel_buffer(int32_t channel);
    float *get_output_channel_buffer(int32_t channel);

    int32_t get_input_midi_count() const {
        return static_cast<int32_t>(in_note_ports.size());
    }
    int32_t get_output_midi_count() const {
        return static_cast<int32_t>(out_note_ports.size());
    }
    void write_midi_in(int32_t bus, const AudioPluginHostMidiEvent &event);
    bool read_midi_out(int32_t bus, AudioPluginHostMidiEvent &out_event);

    int32_t get_input_parameter_count() const {
        return static_cast<int32_t>(input_params.size());
    }
    int32_t get_output_parameter_count() const {
        return static_cast<int32_t>(output_params.size());
    }
    bool get_input_parameter_info(int32_t index, AudioPluginHostParamInfo *out_info) const;
    bool get_output_parameter_info(int32_t index, AudioPluginHostParamInfo *out_info) const;
    static void free_parameter_info(AudioPluginHostParamInfo *info);

    float get_input_parameter_value(int32_t index) const;
    void set_input_parameter_value(int32_t index, float value);
    float get_output_parameter_value(int32_t index) const;
    void set_output_parameter_value(int32_t index, float value);

    void dump_info() const;

    bool get_state(std::vector<uint8_t> &out_data);
    bool set_state(const uint8_t *data, size_t size);

    int has_ui() const;
    bool open_ui(const char *window_api, void *parent_window, const AudioPluginHostUiHostCallbacks *callbacks,
                 int32_t *out_width, int32_t *out_height, int *out_resizable);
    void resize_ui(int32_t width, int32_t height);
    void poll_ui();
    void close_ui();
};

} // namespace clap_backend

#endif // GODOT_CLAP_HOST_H
