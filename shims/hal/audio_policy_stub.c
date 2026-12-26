/*
 * Copyright (C) 2026 BackDroid Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * BackDroid bare-metal audio policy HAL (audio_policy.default.so).
 * Forwards stream volumes, wired headset routing, and microphone input
 * streams to AudioPolicyService using standard AOSP JB/KitKat ABI.
 */

#define LOG_TAG "audio_policy_backdroid"

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cutils/log.h>
#include <hardware/audio_policy.h>
#include <hardware/hardware.h>

#define MAX_STREAM_TYPES 12
#define WIRED_OUT_MASK   (AUDIO_DEVICE_OUT_WIRED_HEADSET | AUDIO_DEVICE_OUT_WIRED_HEADPHONE)

struct stub_audio_policy {
    struct audio_policy policy;
    struct audio_policy_service_ops *aps_ops;
    void *service;
    audio_module_handle_t primary_module;
    audio_io_handle_t primary_output;
    audio_io_handle_t active_input;
    audio_devices_t available_output_devices;
    audio_devices_t available_input_devices;
    audio_devices_t current_out_device;
    audio_policy_forced_cfg_t force_use[AUDIO_POLICY_FORCE_USE_CNT];
    int volume_index[MAX_STREAM_TYPES];
    int vol_min[MAX_STREAM_TYPES];
    int vol_max[MAX_STREAM_TYPES];
    audio_mode_t phone_state;
};

static audio_devices_t select_output_device(const struct stub_audio_policy *sp)
{
    if (sp->available_output_devices & AUDIO_DEVICE_OUT_WIRED_HEADSET)
        return AUDIO_DEVICE_OUT_WIRED_HEADSET;
    if (sp->available_output_devices & AUDIO_DEVICE_OUT_WIRED_HEADPHONE)
        return AUDIO_DEVICE_OUT_WIRED_HEADPHONE;
    return AUDIO_DEVICE_OUT_SPEAKER;
}

static float volume_index_to_amplitude(const struct stub_audio_policy *sp,
                                       audio_stream_type_t stream,
                                       int index)
{
    if (stream < 0 || stream >= MAX_STREAM_TYPES) return 1.0f;
    int vmin = sp->vol_min[stream];
    int vmax = sp->vol_max[stream];
    if (vmax <= vmin) return index > vmin ? 1.0f : 0.0f;
    if (index <= vmin) return 0.0f;
    if (index >= vmax) return 1.0f;

    float frac = (float)(index - vmin) / (float)(vmax - vmin);
    float db = -45.0f * (1.0f - frac);
    float amp = powf(10.0f, db / 20.0f);
    if (amp < 0.0f) amp = 0.0f;
    if (amp > 1.0f) amp = 1.0f;
    return amp;
}

static void push_stream_volume(struct stub_audio_policy *sp,
                               audio_stream_type_t stream,
                               int index)
{
    if (!sp->aps_ops || !sp->aps_ops->set_stream_volume || sp->primary_output <= 0)
        return;
    float vol = volume_index_to_amplitude(sp, stream, index);
    sp->aps_ops->set_stream_volume(sp->service, stream, vol, sp->primary_output, 0);
}

static void push_output_routing(struct stub_audio_policy *sp, audio_devices_t dev)
{
    sp->current_out_device = dev;
    if (!sp->aps_ops || !sp->aps_ops->set_parameters || sp->primary_output <= 0)
        return;
    char kv[32];
    snprintf(kv, sizeof(kv), "routing=%u", (unsigned int)dev);
    sp->aps_ops->set_parameters(sp->service, sp->primary_output, kv, 0);
}

static int ap_set_device_connection_state(struct audio_policy *pol,
                                          audio_devices_t device,
                                          audio_policy_dev_state_t state,
                                          const char *addr)
{
    (void)addr;
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (audio_is_output_device(device)) {
        if (state == AUDIO_POLICY_DEVICE_STATE_AVAILABLE)
            sp->available_output_devices |= device;
        else
            sp->available_output_devices &= ~device;

        audio_devices_t next_dev = select_output_device(sp);
        if (next_dev != sp->current_out_device) {
            push_output_routing(sp, next_dev);
        }
    } else if (audio_is_input_device(device)) {
        if (state == AUDIO_POLICY_DEVICE_STATE_AVAILABLE)
            sp->available_input_devices |= device;
        else
            sp->available_input_devices &= ~device;
    }
    return 0;
}

static audio_policy_dev_state_t ap_get_device_connection_state(
        const struct audio_policy *pol,
        audio_devices_t device,
        const char *addr)
{
    (void)addr;
    const struct stub_audio_policy *sp = (const struct stub_audio_policy *)pol;
    if (audio_is_output_device(device)) {
        if (device == AUDIO_DEVICE_OUT_SPEAKER || (sp->available_output_devices & device))
            return AUDIO_POLICY_DEVICE_STATE_AVAILABLE;
    } else if (audio_is_input_device(device)) {
        if (device == AUDIO_DEVICE_IN_BUILTIN_MIC || (sp->available_input_devices & device))
            return AUDIO_POLICY_DEVICE_STATE_AVAILABLE;
    }
    return AUDIO_POLICY_DEVICE_STATE_UNAVAILABLE;
}

static void ap_set_phone_state(struct audio_policy *pol, audio_mode_t state)
{
    ((struct stub_audio_policy *)pol)->phone_state = state;
}

static void ap_set_ringer_mode(struct audio_policy *pol, uint32_t mode, uint32_t mask)
{
    (void)pol; (void)mode; (void)mask;
}

static void ap_set_force_use(struct audio_policy *pol,
                             audio_policy_force_use_t usage,
                             audio_policy_forced_cfg_t config)
{
    if (usage >= 0 && usage < AUDIO_POLICY_FORCE_USE_CNT) {
        ((struct stub_audio_policy *)pol)->force_use[usage] = config;
    }
}

static audio_policy_forced_cfg_t ap_get_force_use(const struct audio_policy *pol,
                                                  audio_policy_force_use_t usage)
{
    if (usage >= 0 && usage < AUDIO_POLICY_FORCE_USE_CNT) {
        return ((const struct stub_audio_policy *)pol)->force_use[usage];
    }
    return AUDIO_POLICY_FORCE_NONE;
}

static void ap_set_can_mute_enforced_audible(struct audio_policy *pol, bool can_mute)
{
    (void)pol; (void)can_mute;
}

static int ap_init_check(const struct audio_policy *pol)
{
    return (pol && ((const struct stub_audio_policy *)pol)->aps_ops) ? 0 : -ENODEV;
}

static audio_io_handle_t ap_get_output(struct audio_policy *pol,
                                       audio_stream_type_t stream,
                                       uint32_t sampling_rate,
                                       audio_format_t format,
                                       audio_channel_mask_t channel_mask,
                                       audio_output_flags_t flags,
                                       const audio_offload_info_t *offload_info)
{
    (void)stream; (void)sampling_rate; (void)format; (void)channel_mask;
    (void)flags; (void)offload_info;
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (sp->primary_output > 0) {
        return sp->primary_output;
    }
    if (!sp->aps_ops) return 0;

    audio_devices_t dev = select_output_device(sp);
    uint32_t rate = 44100;
    audio_format_t fmt = AUDIO_FORMAT_PCM_16_BIT;
    audio_channel_mask_t mask = AUDIO_CHANNEL_OUT_STEREO;
    uint32_t latency = 24;

#if defined(__ANDROID_API__) && (__ANDROID_API__ >= 17)
    if (sp->primary_module <= 0 && sp->aps_ops->load_hw_module) {
        sp->primary_module = sp->aps_ops->load_hw_module(sp->service, "primary");
    }
    if (sp->primary_module > 0 && sp->aps_ops->open_output_on_module) {
        sp->primary_output = sp->aps_ops->open_output_on_module(
                sp->service, sp->primary_module, &dev, &rate, &fmt, &mask,
                &latency, AUDIO_OUTPUT_FLAG_PRIMARY, NULL);
    }
#endif
    if (sp->primary_output <= 0 && sp->aps_ops->open_output) {
        sp->primary_output = sp->aps_ops->open_output(
                sp->service, &dev, &rate, &fmt, &mask,
                &latency, AUDIO_OUTPUT_FLAG_PRIMARY);
    }
    if (sp->primary_output > 0) {
        for (int s = 0; s < MAX_STREAM_TYPES; s++) {
            push_stream_volume(sp, (audio_stream_type_t)s, sp->volume_index[s]);
        }
        push_output_routing(sp, select_output_device(sp));
    }
    return sp->primary_output;
}

static int ap_start_output(struct audio_policy *pol, audio_io_handle_t output,
                           audio_stream_type_t stream, int session)
{
    (void)session;
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (output == sp->primary_output && stream >= 0 && stream < MAX_STREAM_TYPES) {
        push_stream_volume(sp, stream, sp->volume_index[stream]);
    }
    return 0;
}

static int ap_stop_output(struct audio_policy *pol, audio_io_handle_t output,
                          audio_stream_type_t stream, int session)
{
    (void)pol; (void)output; (void)stream; (void)session;
    return 0;
}

static void ap_release_output(struct audio_policy *pol, audio_io_handle_t output)
{
    (void)pol; (void)output;
}

static audio_io_handle_t ap_get_input(struct audio_policy *pol,
                                      audio_source_t input_source,
                                      uint32_t sampling_rate,
                                      audio_format_t format,
                                      audio_channel_mask_t channel_mask,
                                      audio_in_acoustics_t acoustics)
{
    (void)input_source; (void)acoustics;
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (!sp->aps_ops) return 0;

    audio_devices_t dev = (sp->available_input_devices & AUDIO_DEVICE_IN_WIRED_HEADSET)
                              ? AUDIO_DEVICE_IN_WIRED_HEADSET
                              : AUDIO_DEVICE_IN_BUILTIN_MIC;
    uint32_t rate = sampling_rate ? sampling_rate : 16000;
    audio_format_t fmt = format ? format : AUDIO_FORMAT_PCM_16_BIT;
    audio_channel_mask_t mask = channel_mask ? channel_mask : AUDIO_CHANNEL_IN_MONO;
    audio_io_handle_t input = 0;

#if defined(__ANDROID_API__) && (__ANDROID_API__ >= 17)
    if (sp->primary_module <= 0 && sp->aps_ops->load_hw_module) {
        sp->primary_module = sp->aps_ops->load_hw_module(sp->service, "primary");
    }
    if (sp->primary_module > 0 && sp->aps_ops->open_input_on_module) {
        input = sp->aps_ops->open_input_on_module(
                sp->service, sp->primary_module, &dev, &rate, &fmt, &mask);
    }
#endif
    if (input <= 0 && sp->aps_ops->open_input) {
        input = sp->aps_ops->open_input(
                sp->service, &dev, &rate, &fmt, &mask, acoustics);
    }
    if (input > 0) {
        sp->active_input = input;
    }
    return input;
}

static int ap_start_input(struct audio_policy *pol, audio_io_handle_t input)
{
    (void)pol; (void)input;
    return 0;
}

static int ap_stop_input(struct audio_policy *pol, audio_io_handle_t input)
{
    (void)pol; (void)input;
    return 0;
}

static void ap_release_input(struct audio_policy *pol, audio_io_handle_t input)
{
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (sp->aps_ops && sp->aps_ops->close_input && input > 0) {
        sp->aps_ops->close_input(sp->service, input);
    }
    if (sp->active_input == input) {
        sp->active_input = 0;
    }
}

static void ap_init_stream_volume(struct audio_policy *pol,
                                  audio_stream_type_t stream,
                                  int index_min, int index_max)
{
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (stream >= 0 && stream < MAX_STREAM_TYPES) {
        sp->vol_min[stream] = index_min;
        sp->vol_max[stream] = (index_max > index_min) ? index_max : (index_min + 1);
    }
}

static int ap_set_stream_volume_index(struct audio_policy *pol,
                                      audio_stream_type_t stream,
                                      int index)
{
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (stream >= 0 && stream < MAX_STREAM_TYPES) {
        sp->volume_index[stream] = index;
        push_stream_volume(sp, stream, index);
    }
    return 0;
}

static int ap_get_stream_volume_index(const struct audio_policy *pol,
                                      audio_stream_type_t stream,
                                      int *index)
{
    if (index) {
        *index = (stream >= 0 && stream < MAX_STREAM_TYPES)
                 ? ((const struct stub_audio_policy *)pol)->volume_index[stream]
                 : 0;
    }
    return 0;
}

static int ap_set_stream_volume_index_for_device(struct audio_policy *pol,
                                                 audio_stream_type_t stream,
                                                 int index,
                                                 audio_devices_t device)
{
    struct stub_audio_policy *sp = (struct stub_audio_policy *)pol;
    if (stream >= 0 && stream < MAX_STREAM_TYPES) {
        if (device == select_output_device(sp) || device == AUDIO_DEVICE_OUT_DEFAULT) {
            sp->volume_index[stream] = index;
            push_stream_volume(sp, stream, index);
        }
    }
    return 0;
}

static int ap_get_stream_volume_index_for_device(const struct audio_policy *pol,
                                                 audio_stream_type_t stream,
                                                 int *index,
                                                 audio_devices_t device)
{
    (void)device;
    return ap_get_stream_volume_index(pol, stream, index);
}

static uint32_t ap_get_strategy_for_stream(const struct audio_policy *pol,
                                           audio_stream_type_t stream)
{
    (void)pol; (void)stream;
    return 0;
}

static audio_devices_t ap_get_devices_for_stream(const struct audio_policy *pol,
                                                 audio_stream_type_t stream)
{
    (void)stream;
    return select_output_device((const struct stub_audio_policy *)pol);
}

static audio_io_handle_t ap_get_output_for_effect(struct audio_policy *pol,
                                                  const struct effect_descriptor_s *desc)
{
    (void)desc;
    return ap_get_output(pol, AUDIO_STREAM_MUSIC, 44100,
                         AUDIO_FORMAT_PCM_16_BIT, AUDIO_CHANNEL_OUT_STEREO,
                         AUDIO_OUTPUT_FLAG_PRIMARY, NULL);
}

static int ap_register_effect(struct audio_policy *pol,
                              const struct effect_descriptor_s *desc,
                              audio_io_handle_t output,
                              uint32_t strategy, int session, int id)
{
    (void)pol; (void)desc; (void)output; (void)strategy; (void)session; (void)id;
    return 0;
}

static int ap_unregister_effect(struct audio_policy *pol, int id)
{
    (void)pol; (void)id;
    return 0;
}

static int ap_set_effect_enabled(struct audio_policy *pol, int id, bool enabled)
{
    (void)pol; (void)id; (void)enabled;
    return 0;
}

static bool ap_is_stream_active(const struct audio_policy *pol,
                                audio_stream_type_t stream,
                                uint32_t in_past_ms)
{
    (void)pol; (void)stream; (void)in_past_ms;
    return false;
}

static bool ap_is_stream_active_remotely(const struct audio_policy *pol,
                                         audio_stream_type_t stream,
                                         uint32_t in_past_ms)
{
    (void)pol; (void)stream; (void)in_past_ms;
    return false;
}

static bool ap_is_source_active(const struct audio_policy *pol,
                                audio_source_t source)
{
    (void)pol; (void)source;
    return false;
}

static int ap_dump(const struct audio_policy *pol, int fd)
{
    (void)pol; (void)fd;
    return 0;
}

static bool ap_is_offload_supported(const struct audio_policy *pol,
                                    const audio_offload_info_t *info)
{
    (void)pol; (void)info;
    return false;
}

static int create_audio_policy(const struct audio_policy_device *device,
                               struct audio_policy_service_ops *aps_ops,
                               void *service,
                               struct audio_policy **ap)
{
    (void)device;
    if (!ap) return -EINVAL;

    struct stub_audio_policy *sp = (struct stub_audio_policy *)calloc(1, sizeof(*sp));
    if (!sp) return -ENOMEM;

    sp->aps_ops = aps_ops;
    sp->service = service;
    sp->available_output_devices = AUDIO_DEVICE_OUT_SPEAKER;
    sp->available_input_devices = AUDIO_DEVICE_IN_BUILTIN_MIC;
    sp->current_out_device = AUDIO_DEVICE_OUT_SPEAKER;
    sp->phone_state = AUDIO_MODE_NORMAL;
    for (int i = 0; i < MAX_STREAM_TYPES; i++) {
        sp->vol_min[i] = 0;
        sp->vol_max[i] = 15;
        sp->volume_index[i] = 10;
    }

    sp->policy.set_device_connection_state = ap_set_device_connection_state;
    sp->policy.get_device_connection_state = ap_get_device_connection_state;
    sp->policy.set_phone_state = ap_set_phone_state;
    sp->policy.set_ringer_mode = ap_set_ringer_mode;
    sp->policy.set_force_use = ap_set_force_use;
    sp->policy.get_force_use = ap_get_force_use;
    sp->policy.set_can_mute_enforced_audible = ap_set_can_mute_enforced_audible;
    sp->policy.init_check = ap_init_check;
    sp->policy.get_output = ap_get_output;
    sp->policy.start_output = ap_start_output;
    sp->policy.stop_output = ap_stop_output;
    sp->policy.release_output = ap_release_output;
    sp->policy.get_input = ap_get_input;
    sp->policy.start_input = ap_start_input;
    sp->policy.stop_input = ap_stop_input;
    sp->policy.release_input = ap_release_input;
    sp->policy.init_stream_volume = ap_init_stream_volume;
    sp->policy.set_stream_volume_index = ap_set_stream_volume_index;
    sp->policy.get_stream_volume_index = ap_get_stream_volume_index;
    sp->policy.set_stream_volume_index_for_device = ap_set_stream_volume_index_for_device;
    sp->policy.get_stream_volume_index_for_device = ap_get_stream_volume_index_for_device;
    sp->policy.get_strategy_for_stream = ap_get_strategy_for_stream;
    sp->policy.get_devices_for_stream = ap_get_devices_for_stream;
    sp->policy.get_output_for_effect = ap_get_output_for_effect;
    sp->policy.register_effect = ap_register_effect;
    sp->policy.unregister_effect = ap_unregister_effect;
    sp->policy.set_effect_enabled = ap_set_effect_enabled;
    sp->policy.is_stream_active = ap_is_stream_active;
    sp->policy.is_stream_active_remotely = ap_is_stream_active_remotely;
    sp->policy.is_source_active = ap_is_source_active;
    sp->policy.dump = ap_dump;
    sp->policy.is_offload_supported = ap_is_offload_supported;

    *ap = &sp->policy;
    ALOGI("BackDroid audio policy HAL created (volume + headset routing + capture)");
    return 0;
}

static int destroy_audio_policy(const struct audio_policy_device *device,
                                struct audio_policy *ap)
{
    (void)device;
    free(ap);
    return 0;
}

static int ap_dev_close(struct hw_device_t *device)
{
    free(device);
    return 0;
}

static int ap_dev_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
    if (!name || strcmp(name, AUDIO_POLICY_INTERFACE) != 0)
        return -EINVAL;

    struct audio_policy_device *dev = (struct audio_policy_device *)calloc(1, sizeof(*dev));
    if (!dev) return -ENOMEM;

    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = 0;
    dev->common.module = (struct hw_module_t *)module;
    dev->common.close = ap_dev_close;
    dev->create_audio_policy = create_audio_policy;
    dev->destroy_audio_policy = destroy_audio_policy;

    *device = &dev->common;
    return 0;
}

static struct hw_module_methods_t ap_module_methods = {
    .open = ap_dev_open,
};

struct audio_policy_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .version_major = 1,
        .version_minor = 0,
        .id = AUDIO_POLICY_HARDWARE_MODULE_ID,
        .name = "BackDroid Bare-Metal Audio Policy HAL",
        .author = "BackDroid Contributors",
        .methods = &ap_module_methods,
    },
};
