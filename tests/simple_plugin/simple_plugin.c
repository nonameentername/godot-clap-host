#include <clap/clap.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct SimplePlugin {
    clap_plugin_t plugin;
    const clap_host_t *host;
    double sample_rate;
    double phase;
    double gain;
    int32_t active_note;
    double note_freq;
} SimplePlugin;

static const char *const kFeatures[] = {
    CLAP_PLUGIN_FEATURE_INSTRUMENT,
    CLAP_PLUGIN_FEATURE_SYNTHESIZER,
    CLAP_PLUGIN_FEATURE_STEREO,
    NULL,
};

static const clap_plugin_descriptor_t kDescriptor = {
    .clap_version = CLAP_VERSION_INIT,
    .id = "com.nonameentername.simple_plugin",
    .name = "Simple CLAP Synth",
    .vendor = "nonameentername",
    .url = "https://github.com/nonameentername/godot-clap-host",
    .manual_url = "",
    .support_url = "",
    .version = "0.1.0",
    .description = "Self-contained sine synth CLAP plugin for CI and local testing",
    .features = kFeatures,
};

static uint32_t CLAP_ABI audio_ports_count(const clap_plugin_t *plugin, bool is_input) {
    (void)plugin;
    return is_input ? 0u : 1u;
}

static bool CLAP_ABI audio_ports_get(const clap_plugin_t *plugin, uint32_t index, bool is_input,
                                     clap_audio_port_info_t *info) {
    (void)plugin;
    if (is_input || index != 0u || info == NULL) {
        return false;
    }
    memset(info, 0, sizeof(*info));
    info->id = 0;
    snprintf(info->name, sizeof(info->name), "Main Output");
    info->channel_count = 2;
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = CLAP_INVALID_ID;
    return true;
}

static const clap_plugin_audio_ports_t kAudioPortsExt = {
    .count = audio_ports_count,
    .get = audio_ports_get,
};

static uint32_t CLAP_ABI note_ports_count(const clap_plugin_t *plugin, bool is_input) {
    (void)plugin;
    return is_input ? 1u : 0u;
}

static bool CLAP_ABI note_ports_get(const clap_plugin_t *plugin, uint32_t index, bool is_input,
                                    clap_note_port_info_t *info) {
    (void)plugin;
    if (!is_input || index != 0u || info == NULL) {
        return false;
    }
    memset(info, 0, sizeof(*info));
    info->id = 0;
    info->supported_dialects = CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    snprintf(info->name, sizeof(info->name), "Note Input");
    return true;
}

static const clap_plugin_note_ports_t kNotePortsExt = {
    .count = note_ports_count,
    .get = note_ports_get,
};

static uint32_t CLAP_ABI params_count(const clap_plugin_t *plugin) {
    (void)plugin;
    return 1u;
}

static bool CLAP_ABI params_get_info(const clap_plugin_t *plugin, uint32_t param_index, clap_param_info_t *info) {
    (void)plugin;
    if (param_index != 0u || info == NULL) {
        return false;
    }
    memset(info, 0, sizeof(*info));
    info->id = 0;
    info->flags = CLAP_PARAM_IS_AUTOMATABLE;
    snprintf(info->name, sizeof(info->name), "Gain");
    snprintf(info->module, sizeof(info->module), "Main");
    info->min_value = 0.0;
    info->max_value = 1.0;
    info->default_value = 0.25;
    return true;
}

static bool CLAP_ABI params_get_value(const clap_plugin_t *plugin, clap_id param_id, double *out_value) {
    if (plugin == NULL || param_id != 0u || out_value == NULL) {
        return false;
    }
    const SimplePlugin *p = (const SimplePlugin *)plugin->plugin_data;
    *out_value = p->gain;
    return true;
}

static bool CLAP_ABI params_value_to_text(const clap_plugin_t *plugin, clap_id param_id, double value, char *out_buffer,
                                          uint32_t out_buffer_capacity) {
    (void)plugin;
    if (param_id != 0u || out_buffer == NULL || out_buffer_capacity == 0u) {
        return false;
    }
    snprintf(out_buffer, out_buffer_capacity, "%.2f", value);
    return true;
}

static bool CLAP_ABI params_text_to_value(const clap_plugin_t *plugin, clap_id param_id, const char *param_value_text,
                                          double *out_value) {
    (void)plugin;
    if (param_id != 0u || param_value_text == NULL || out_value == NULL) {
        return false;
    }
    *out_value = strtod(param_value_text, NULL);
    return true;
}

static void handle_event(SimplePlugin *p, const clap_event_header_t *hdr) {
    if (hdr == NULL || hdr->space_id != CLAP_CORE_EVENT_SPACE_ID) {
        return;
    }
    if (hdr->type == CLAP_EVENT_PARAM_VALUE) {
        const clap_event_param_value_t *ev = (const clap_event_param_value_t *)hdr;
        if (ev->param_id == 0u) {
            p->gain = ev->value;
            if (p->gain < 0.0) {
                p->gain = 0.0;
            }
            if (p->gain > 1.0) {
                p->gain = 1.0;
            }
        }
    } else if (hdr->type == CLAP_EVENT_NOTE_ON) {
        const clap_event_note_t *ev = (const clap_event_note_t *)hdr;
        p->active_note = ev->key;
        p->note_freq = 440.0 * pow(2.0, ((double)ev->key - 69.0) / 12.0);
    } else if (hdr->type == CLAP_EVENT_NOTE_OFF || hdr->type == CLAP_EVENT_NOTE_CHOKE) {
        const clap_event_note_t *ev = (const clap_event_note_t *)hdr;
        if (ev->key == p->active_note || ev->key < 0) {
            p->active_note = -1;
        }
    } else if (hdr->type == CLAP_EVENT_MIDI) {
        const clap_event_midi_t *ev = (const clap_event_midi_t *)hdr;
        const uint8_t status = ev->data[0] & 0xF0u;
        if (status == 0x90u && ev->data[2] > 0u) {
            p->active_note = ev->data[1];
            p->note_freq = 440.0 * pow(2.0, ((double)ev->data[1] - 69.0) / 12.0);
        } else if (status == 0x80u || (status == 0x90u && ev->data[2] == 0u)) {
            if (ev->data[1] == p->active_note) {
                p->active_note = -1;
            }
        }
    }
}

static void CLAP_ABI params_flush(const clap_plugin_t *plugin, const clap_input_events_t *in,
                                  const clap_output_events_t *out) {
    (void)out;
    if (plugin == NULL || in == NULL) {
        return;
    }
    SimplePlugin *p = (SimplePlugin *)plugin->plugin_data;
    const uint32_t count = in->size(in);
    for (uint32_t i = 0; i < count; ++i) {
        handle_event(p, in->get(in, i));
    }
}

static const clap_plugin_params_t kParamsExt = {
    .count = params_count,
    .get_info = params_get_info,
    .get_value = params_get_value,
    .value_to_text = params_value_to_text,
    .text_to_value = params_text_to_value,
    .flush = params_flush,
};

typedef struct SimplePluginState {
    uint32_t magic;
    double gain;
} SimplePluginState;

static const uint32_t kSimpleStateMagic = 0x534D504Cu; // "SMPL"

static bool CLAP_ABI state_save(const clap_plugin_t *plugin, const clap_ostream_t *stream) {
    if (plugin == NULL || stream == NULL || stream->write == NULL) {
        return false;
    }
    const SimplePlugin *p = (const SimplePlugin *)plugin->plugin_data;
    SimplePluginState st;
    st.magic = kSimpleStateMagic;
    st.gain = p->gain;
    const uint8_t *ptr = (const uint8_t *)&st;
    size_t remaining = sizeof(st);
    while (remaining > 0) {
        int64_t written = stream->write(stream, ptr, remaining);
        if (written <= 0) {
            return false;
        }
        ptr += (size_t)written;
        remaining -= (size_t)written;
    }
    return true;
}

static bool CLAP_ABI state_load(const clap_plugin_t *plugin, const clap_istream_t *stream) {
    if (plugin == NULL || stream == NULL || stream->read == NULL) {
        return false;
    }
    SimplePlugin *p = (SimplePlugin *)plugin->plugin_data;
    SimplePluginState st;
    uint8_t *ptr = (uint8_t *)&st;
    size_t remaining = sizeof(st);
    while (remaining > 0) {
        int64_t got = stream->read(stream, ptr, remaining);
        if (got <= 0) {
            return false;
        }
        ptr += (size_t)got;
        remaining -= (size_t)got;
    }
    if (st.magic != kSimpleStateMagic) {
        return false;
    }
    if (st.gain < 0.0) {
        st.gain = 0.0;
    }
    if (st.gain > 1.0) {
        st.gain = 1.0;
    }
    p->gain = st.gain;
    return true;
}

static const clap_plugin_state_t kStateExt = {
    .save = state_save,
    .load = state_load,
};

static bool CLAP_ABI plugin_init(const clap_plugin_t *plugin) {
    (void)plugin;
    return true;
}

static void CLAP_ABI plugin_destroy(const clap_plugin_t *plugin) {
    if (plugin != NULL) {
        free(plugin->plugin_data);
    }
}

static bool CLAP_ABI plugin_activate(const clap_plugin_t *plugin, double sample_rate, uint32_t min_frames_count,
                                     uint32_t max_frames_count) {
    (void)min_frames_count;
    (void)max_frames_count;
    if (plugin == NULL || sample_rate <= 0.0) {
        return false;
    }
    SimplePlugin *p = (SimplePlugin *)plugin->plugin_data;
    p->sample_rate = sample_rate;
    p->phase = 0.0;
    return true;
}

static void CLAP_ABI plugin_deactivate(const clap_plugin_t *plugin) {
    (void)plugin;
}

static bool CLAP_ABI plugin_start_processing(const clap_plugin_t *plugin) {
    (void)plugin;
    return true;
}

static void CLAP_ABI plugin_stop_processing(const clap_plugin_t *plugin) {
    (void)plugin;
}

static void CLAP_ABI plugin_reset(const clap_plugin_t *plugin) {
    if (plugin != NULL) {
        SimplePlugin *p = (SimplePlugin *)plugin->plugin_data;
        p->phase = 0.0;
        p->active_note = -1;
    }
}

static clap_process_status CLAP_ABI plugin_process(const clap_plugin_t *plugin, const clap_process_t *process) {
    if (plugin == NULL || process == NULL) {
        return CLAP_PROCESS_ERROR;
    }
    SimplePlugin *p = (SimplePlugin *)plugin->plugin_data;

    const uint32_t ev_count = process->in_events ? process->in_events->size(process->in_events) : 0u;
    uint32_t ev_idx = 0u;

    float *out_l = (process->audio_outputs_count > 0u && process->audio_outputs[0].channel_count > 0u)
                       ? process->audio_outputs[0].data32[0]
                       : NULL;
    float *out_r = (process->audio_outputs_count > 0u && process->audio_outputs[0].channel_count > 1u)
                       ? process->audio_outputs[0].data32[1]
                       : NULL;

    for (uint32_t frame = 0; frame < process->frames_count; ++frame) {
        while (ev_idx < ev_count) {
            const clap_event_header_t *hdr = process->in_events->get(process->in_events, ev_idx);
            if (hdr == NULL || hdr->time > frame) {
                break;
            }
            handle_event(p, hdr);
            ++ev_idx;
        }

        float sample = 0.0f;
        if (p->active_note >= 0 && p->sample_rate > 0.0) {
            sample = (float)(sin(2.0 * M_PI * p->phase) * p->gain);
            p->phase += p->note_freq / p->sample_rate;
            if (p->phase >= 1.0) {
                p->phase -= 1.0;
            }
        }
        if (out_l) {
            out_l[frame] = sample;
        }
        if (out_r) {
            out_r[frame] = sample;
        }
    }

    while (ev_idx < ev_count) {
        handle_event(p, process->in_events->get(process->in_events, ev_idx));
        ++ev_idx;
    }

    return CLAP_PROCESS_CONTINUE;
}

static const void *CLAP_ABI plugin_get_extension(const clap_plugin_t *plugin, const char *id) {
    (void)plugin;
    if (id == NULL) {
        return NULL;
    }
    if (strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0) {
        return &kAudioPortsExt;
    }
    if (strcmp(id, CLAP_EXT_NOTE_PORTS) == 0) {
        return &kNotePortsExt;
    }
    if (strcmp(id, CLAP_EXT_PARAMS) == 0) {
        return &kParamsExt;
    }
    if (strcmp(id, CLAP_EXT_STATE) == 0) {
        return &kStateExt;
    }
    return NULL;
}

static void CLAP_ABI plugin_on_main_thread(const clap_plugin_t *plugin) {
    (void)plugin;
}

static uint32_t CLAP_ABI factory_get_plugin_count(const clap_plugin_factory_t *factory) {
    (void)factory;
    return 1u;
}

static const clap_plugin_descriptor_t *CLAP_ABI factory_get_plugin_descriptor(const clap_plugin_factory_t *factory,
                                                                              uint32_t index) {
    (void)factory;
    return index == 0u ? &kDescriptor : NULL;
}

static const clap_plugin_t *CLAP_ABI factory_create_plugin(const clap_plugin_factory_t *factory,
                                                           const clap_host_t *host, const char *plugin_id) {
    (void)factory;
    if (host == NULL || plugin_id == NULL || strcmp(plugin_id, kDescriptor.id) != 0) {
        return NULL;
    }
    SimplePlugin *p = (SimplePlugin *)calloc(1, sizeof(SimplePlugin));
    if (p == NULL) {
        return NULL;
    }
    p->host = host;
    p->sample_rate = 48000.0;
    p->gain = 0.25;
    p->active_note = -1;
    p->note_freq = 440.0;

    p->plugin.desc = &kDescriptor;
    p->plugin.plugin_data = p;
    p->plugin.init = plugin_init;
    p->plugin.destroy = plugin_destroy;
    p->plugin.activate = plugin_activate;
    p->plugin.deactivate = plugin_deactivate;
    p->plugin.start_processing = plugin_start_processing;
    p->plugin.stop_processing = plugin_stop_processing;
    p->plugin.reset = plugin_reset;
    p->plugin.process = plugin_process;
    p->plugin.get_extension = plugin_get_extension;
    p->plugin.on_main_thread = plugin_on_main_thread;
    return &p->plugin;
}

static const clap_plugin_factory_t kFactory = {
    .get_plugin_count = factory_get_plugin_count,
    .get_plugin_descriptor = factory_get_plugin_descriptor,
    .create_plugin = factory_create_plugin,
};

static bool CLAP_ABI entry_init(const char *plugin_path) {
    (void)plugin_path;
    return true;
}

static void CLAP_ABI entry_deinit(void) {
}

static const void *CLAP_ABI entry_get_factory(const char *factory_id) {
    if (factory_id != NULL && strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0) {
        return &kFactory;
    }
    return NULL;
}

CLAP_EXPORT const clap_plugin_entry_t clap_entry = {
    .clap_version = CLAP_VERSION_INIT,
    .init = entry_init,
    .deinit = entry_deinit,
    .get_factory = entry_get_factory,
};
