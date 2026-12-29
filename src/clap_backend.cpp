#include "clap_host.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

struct ClapBackendState {
    std::mutex mutex;
    std::string search_path;
};

char *dup_cstr(const std::string &s) {
    char *copy = static_cast<char *>(std::malloc(s.size() + 1));
    if (copy) {
        std::memcpy(copy, s.c_str(), s.size() + 1);
    }
    return copy;
}

// --- Instance vtable wrappers ---

int clap_inst_load_plugin(void *user_data, const char *uri) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && uri && inst->load_plugin(uri)) ? 1 : 0;
}

int clap_inst_prepare(void *user_data, int32_t max_frames) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && inst->prepare(max_frames)) ? 1 : 0;
}

int clap_inst_activate(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && inst->activate()) ? 1 : 0;
}

void clap_inst_deactivate(void *user_data) {
    if (auto *inst = static_cast<clap_backend::ClapInstance *>(user_data)) {
        inst->deactivate();
    }
}

int clap_inst_perform(void *user_data, int32_t frames) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->perform(frames) : 0;
}

int32_t clap_inst_get_in_ch(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_input_channel_count() : 0;
}

int32_t clap_inst_get_out_ch(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_output_channel_count() : 0;
}

float *clap_inst_get_in_buf(void *user_data, int32_t ch) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_input_channel_buffer(ch) : nullptr;
}

float *clap_inst_get_out_buf(void *user_data, int32_t ch) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_output_channel_buffer(ch) : nullptr;
}

int32_t clap_inst_get_in_midi(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_input_midi_count() : 0;
}

int32_t clap_inst_get_out_midi(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_output_midi_count() : 0;
}

void clap_inst_write_midi_in(void *user_data, int32_t bus, const AudioPluginHostMidiEvent *event) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    if (inst && event) {
        inst->write_midi_in(bus, *event);
    }
}

int clap_inst_read_midi_out(void *user_data, int32_t bus, AudioPluginHostMidiEvent *out_event) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && out_event && inst->read_midi_out(bus, *out_event)) ? 1 : 0;
}

int32_t clap_inst_get_in_param_count(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_input_parameter_count() : 0;
}

int32_t clap_inst_get_out_param_count(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_output_parameter_count() : 0;
}

int clap_inst_get_in_param_info(void *user_data, int32_t index, AudioPluginHostParamInfo *out_info) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && inst->get_input_parameter_info(index, out_info)) ? 1 : 0;
}

int clap_inst_get_out_param_info(void *user_data, int32_t index, AudioPluginHostParamInfo *out_info) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && inst->get_output_parameter_info(index, out_info)) ? 1 : 0;
}

void clap_inst_free_param_info(void *, AudioPluginHostParamInfo *info) {
    clap_backend::ClapInstance::free_parameter_info(info);
}

float clap_inst_get_in_param_value(void *user_data, int32_t index) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_input_parameter_value(index) : 0.0f;
}

void clap_inst_set_in_param_value(void *user_data, int32_t index, float value) {
    if (auto *inst = static_cast<clap_backend::ClapInstance *>(user_data)) {
        inst->set_input_parameter_value(index, value);
    }
}

float clap_inst_get_out_param_value(void *user_data, int32_t index) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->get_output_parameter_value(index) : 0.0f;
}

void clap_inst_set_out_param_value(void *user_data, int32_t index, float value) {
    if (auto *inst = static_cast<clap_backend::ClapInstance *>(user_data)) {
        inst->set_output_parameter_value(index, value);
    }
}

void clap_inst_dump_info(void *user_data) {
    if (auto *inst = static_cast<clap_backend::ClapInstance *>(user_data)) {
        inst->dump_info();
    }
}

void clap_inst_destroy(void *user_data) {
    delete static_cast<clap_backend::ClapInstance *>(user_data);
}

int clap_inst_get_state(void *user_data, AudioPluginHostBlob *out_state) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    if (!inst || !out_state) {
        return 0;
    }
    out_state->data = nullptr;
    out_state->size = 0;

    std::vector<uint8_t> bytes;
    if (!inst->get_state(bytes)) {
        return 0;
    }
    if (!bytes.empty()) {
        out_state->data = static_cast<uint8_t *>(std::malloc(bytes.size()));
        if (!out_state->data) {
            return 0;
        }
        std::memcpy(out_state->data, bytes.data(), bytes.size());
        out_state->size = bytes.size();
    }
    return 1;
}

void clap_inst_free_state(void *, AudioPluginHostBlob *state) {
    if (!state) {
        return;
    }
    std::free(state->data);
    state->data = nullptr;
    state->size = 0;
}

int clap_inst_set_state(void *user_data, const uint8_t *data, size_t size) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && inst->set_state(data, size)) ? 1 : 0;
}

int clap_inst_has_ui(void *user_data) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return inst ? inst->has_ui() : AUDIO_PLUGIN_HOST_UI_NONE;
}

int clap_inst_open_ui(void *user_data, const char *window_api, void *parent_window,
                      const AudioPluginHostUiHostCallbacks *callbacks, int32_t *out_width, int32_t *out_height,
                      int *out_resizable) {
    auto *inst = static_cast<clap_backend::ClapInstance *>(user_data);
    return (inst && inst->open_ui(window_api, parent_window, callbacks, out_width, out_height, out_resizable)) ? 1 : 0;
}

void clap_inst_resize_ui(void *user_data, int32_t width, int32_t height) {
    if (auto *inst = static_cast<clap_backend::ClapInstance *>(user_data)) {
        inst->resize_ui(width, height);
    }
}

void clap_inst_poll_ui(void *user_data) {
    if (auto *inst = static_cast<clap_backend::ClapInstance *>(user_data)) {
        inst->poll_ui();
    }
}

void clap_inst_close_ui(void *user_data) {
    if (auto *inst = static_cast<clap_backend::ClapInstance *>(user_data)) {
        inst->close_ui();
    }
}

// --- Backend vtable wrappers ---

void clap_backend_set_search_path(void *user_data, const char *path) {
    auto *state = static_cast<ClapBackendState *>(user_data);
    if (!state) {
        return;
    }
    std::lock_guard<std::mutex> lock(state->mutex);
    state->search_path = path ? path : "";
}

int clap_backend_can_load(void *, const char *uri) {
    if (!uri) {
        return 0;
    }
    std::string bundle;
    std::string id;
    return clap_backend::parse_clap_uri(uri, bundle, id) ? 1 : 0;
}

int clap_backend_get_plugins(void *user_data, int include_names, AudioPluginHostPluginList *out_list) {
    auto *state = static_cast<ClapBackendState *>(user_data);
    if (!state || !out_list) {
        return 0;
    }

    std::string search_path;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        search_path = state->search_path;
    }

    const auto plugins = clap_backend::scan_plugins(search_path, include_names != 0);
    out_list->count = plugins.size();
    out_list->items = nullptr;
    if (!plugins.empty()) {
        out_list->items =
            static_cast<AudioPluginHostPluginInfo *>(std::calloc(plugins.size(), sizeof(AudioPluginHostPluginInfo)));
        if (!out_list->items) {
            out_list->count = 0;
            return 0;
        }
        for (size_t i = 0; i < plugins.size(); ++i) {
            out_list->items[i].uri = dup_cstr(plugins[i].uri);
            out_list->items[i].name = dup_cstr(plugins[i].name);
            out_list->items[i].format_id = dup_cstr("clap");
        }
    }
    return 1;
}

void clap_backend_free_plugin_list(void *, AudioPluginHostPluginList *list) {
    if (!list || !list->items) {
        return;
    }
    for (size_t i = 0; i < list->count; ++i) {
        std::free(const_cast<char *>(list->items[i].uri));
        std::free(const_cast<char *>(list->items[i].name));
        std::free(const_cast<char *>(list->items[i].format_id));
    }
    std::free(list->items);
    list->items = nullptr;
    list->count = 0;
}

int clap_backend_get_plugin_name(void *user_data, const char *uri, char *out_buf, size_t buf_size) {
    auto *state = static_cast<ClapBackendState *>(user_data);
    if (!state || !uri || !out_buf || buf_size == 0) {
        return 0;
    }
    std::string search_path;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        search_path = state->search_path;
    }
    const std::string name = clap_backend::resolve_plugin_name(search_path, uri);
    if (name.empty()) {
        return 0;
    }
    std::snprintf(out_buf, buf_size, "%s", name.c_str());
    return 1;
}

int clap_backend_create_instance(void *user_data, double sample_rate, int32_t block_size,
                                 AudioPluginHostBackendInstance *out_inst) {
    auto *state = static_cast<ClapBackendState *>(user_data);
    if (!state || !out_inst) {
        return 0;
    }

    std::string search_path;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        search_path = state->search_path;
    }

    auto *inst = new clap_backend::ClapInstance(sample_rate, block_size, std::move(search_path));

    std::memset(out_inst, 0, sizeof(*out_inst));
    out_inst->user_data = inst;
    out_inst->load_plugin = clap_inst_load_plugin;
    out_inst->prepare = clap_inst_prepare;
    out_inst->activate = clap_inst_activate;
    out_inst->deactivate = clap_inst_deactivate;
    out_inst->perform = clap_inst_perform;
    out_inst->get_input_channel_count = clap_inst_get_in_ch;
    out_inst->get_output_channel_count = clap_inst_get_out_ch;
    out_inst->get_input_channel_buffer = clap_inst_get_in_buf;
    out_inst->get_output_channel_buffer = clap_inst_get_out_buf;
    out_inst->get_input_midi_count = clap_inst_get_in_midi;
    out_inst->get_output_midi_count = clap_inst_get_out_midi;
    out_inst->write_midi_in = clap_inst_write_midi_in;
    out_inst->read_midi_out = clap_inst_read_midi_out;
    out_inst->get_input_parameter_count = clap_inst_get_in_param_count;
    out_inst->get_output_parameter_count = clap_inst_get_out_param_count;
    out_inst->get_input_parameter_info = clap_inst_get_in_param_info;
    out_inst->get_output_parameter_info = clap_inst_get_out_param_info;
    out_inst->free_parameter_info = clap_inst_free_param_info;
    out_inst->get_input_parameter_value = clap_inst_get_in_param_value;
    out_inst->set_input_parameter_value = clap_inst_set_in_param_value;
    out_inst->get_output_parameter_value = clap_inst_get_out_param_value;
    out_inst->set_output_parameter_value = clap_inst_set_out_param_value;
    out_inst->dump_info = clap_inst_dump_info;
    out_inst->destroy = clap_inst_destroy;
    out_inst->get_state = clap_inst_get_state;
    out_inst->free_state = clap_inst_free_state;
    out_inst->set_state = clap_inst_set_state;
    out_inst->has_ui = clap_inst_has_ui;
    out_inst->open_ui = clap_inst_open_ui;
    out_inst->resize_ui = clap_inst_resize_ui;
    out_inst->poll_ui = clap_inst_poll_ui;
    out_inst->close_ui = clap_inst_close_ui;
    return 1;
}

void clap_backend_destroy(void *user_data) {
    delete static_cast<ClapBackendState *>(user_data);
}

} // namespace

extern "C" AUDIO_PLUGIN_HOST_BACKEND_EXPORT int audio_plugin_host_create_backend(AudioPluginHostBackend *out_backend) {
    if (!out_backend) {
        return 0;
    }

    auto *state = new ClapBackendState();
    std::memset(out_backend, 0, sizeof(*out_backend));
    out_backend->abi_version = AUDIO_PLUGIN_HOST_BACKEND_ABI_VERSION;
    out_backend->format_id = "clap";
    out_backend->display_name = "CLAP";
    out_backend->user_data = state;
    out_backend->set_search_path = clap_backend_set_search_path;
    out_backend->can_load = clap_backend_can_load;
    out_backend->get_plugins = clap_backend_get_plugins;
    out_backend->free_plugin_list = clap_backend_free_plugin_list;
    out_backend->get_plugin_name = clap_backend_get_plugin_name;
    out_backend->create_instance = clap_backend_create_instance;
    out_backend->destroy = clap_backend_destroy;
    return 1;
}
