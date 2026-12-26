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
 * BackDroid bare-metal TinyALSA primary audio HAL (audio.primary.default.so).
 *  - Probes card 0 (/dev/snd/pcmC0D0p) and mixer controls at open time.
 *  - Drives MT6765 + MT6357 ASoC playback (pcmC0D0p), capture (pcmC0D1c),
 *    speaker/headset/earpiece routing, and mic PGA switches on cactus.
 *  - Falls back cleanly to timed null PCM when /dev/snd/pcmC0D0p is absent
 *    (e.g. QEMU verification), preserving zero QEMU dependencies.
 */

#define LOG_TAG "audio_hw_backdroid"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cutils/log.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>
#include <tinyalsa/asoundlib.h>

#define DEFAULT_SAMPLE_RATE   44100
#define PCM_PERIOD_SIZE       1024
#define PCM_PERIOD_COUNT      4
#define OUT_BUFFER_BYTES      4096
#define IN_BUFFER_BYTES       2048
#define OUT_LATENCY_MS        46

struct backdroid_audio_device {
    struct audio_hw_device device;
    pthread_mutex_t lock;
    struct mixer *mixer;
    bool has_alsa;
    bool has_capture;
    bool mic_mute;
    bool master_mute;
    float master_volume;
    audio_mode_t mode;
};

struct backdroid_stream_out {
    struct audio_stream_out stream;
    pthread_mutex_t lock;
    struct pcm *pcm;
    uint32_t sample_rate;
    audio_channel_mask_t channels;
    audio_format_t format;
    audio_devices_t devices;
    uint64_t frames_written;
    struct backdroid_audio_device *dev;
};

struct backdroid_stream_in {
    struct audio_stream_in stream;
    pthread_mutex_t lock;
    struct pcm *pcm;
    uint32_t sample_rate;
    audio_channel_mask_t channels;
    audio_format_t format;
    audio_devices_t devices;
    struct backdroid_audio_device *dev;
};

static size_t frame_size_bytes(audio_format_t format, audio_channel_mask_t mask)
{
    size_t ch = (size_t)__builtin_popcount((unsigned int)mask);
    if (ch == 0) ch = 2;
    size_t bps = (format == AUDIO_FORMAT_PCM_8_BIT) ? 1 : 2;
    return ch * bps;
}

static void sleep_for_bytes(size_t bytes, uint32_t sample_rate,
                            audio_format_t format, audio_channel_mask_t mask)
{
    size_t fsz = frame_size_bytes(format, mask);
    if (fsz == 0 || sample_rate == 0) return;
    uint64_t frames = bytes / fsz;
    uint64_t usec = (frames * 1000000ULL) / sample_rate;
    if (usec > 0 && usec <= 250000ULL) {
        usleep((useconds_t)usec);
    }
}

static void set_enum_ctl(struct mixer *mixer, const char *name, const char *val)
{
    if (!mixer || !name || !val) return;
    struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, name);
    if (ctl) {
        mixer_ctl_set_enum_by_string(ctl, val);
    }
}

static void disable_out_amps_locked(struct backdroid_audio_device *adev)
{
    if (!adev->mixer) return;
    set_enum_ctl(adev->mixer, "Ext_Speaker_Amp_Switch", "Off");
    set_enum_ctl(adev->mixer, "Speaker_Amp_Switch", "Off");
    set_enum_ctl(adev->mixer, "Audio_Amp_L_Switch", "Off");
    set_enum_ctl(adev->mixer, "Audio_Amp_R_Switch", "Off");
    set_enum_ctl(adev->mixer, "Voice_Amp_Switch", "Off");
}

static void apply_out_route_locked(struct backdroid_audio_device *adev, audio_devices_t devices)
{
    if (!adev->mixer) return;
    disable_out_amps_locked(adev);

    if (devices & (AUDIO_DEVICE_OUT_WIRED_HEADPHONE | AUDIO_DEVICE_OUT_WIRED_HEADSET)) {
        set_enum_ctl(adev->mixer, "Headset_PGAL_GAIN", "0Db");
        set_enum_ctl(adev->mixer, "Headset_PGAR_GAIN", "0Db");
        set_enum_ctl(adev->mixer, "Audio_Amp_L_Switch", "On");
        set_enum_ctl(adev->mixer, "Audio_Amp_R_Switch", "On");
        ALOGI("Audio route -> wired headset (0x%x)", (unsigned int)devices);
    } else if (devices & AUDIO_DEVICE_OUT_EARPIECE) {
        set_enum_ctl(adev->mixer, "Handset_PGA_GAIN", "0Db");
        set_enum_ctl(adev->mixer, "Voice_Amp_Switch", "On");
        ALOGI("Audio route -> earpiece (0x%x)", (unsigned int)devices);
    } else {
        set_enum_ctl(adev->mixer, "Audio_Speaker_class_Switch", "CLASSAB");
        set_enum_ctl(adev->mixer, "Lineout_PGAL_GAIN", "0Db");
        set_enum_ctl(adev->mixer, "Lineout_PGAR_GAIN", "0Db");
        set_enum_ctl(adev->mixer, "Speaker_Amp_Switch", "On");
        set_enum_ctl(adev->mixer, "Ext_Speaker_Amp_Switch", "On");
        ALOGI("Audio route -> speaker (0x%x)", (unsigned int)devices);
    }
}

static void enable_mic_route_locked(struct backdroid_audio_device *adev)
{
    if (!adev->mixer) return;
    set_enum_ctl(adev->mixer, "Audio_MicSource1_Setting", "ADC1");
    set_enum_ctl(adev->mixer, "Audio_ADC_1_Switch", "On");
    set_enum_ctl(adev->mixer, "Audio_ADC_2_Switch", "On");
    set_enum_ctl(adev->mixer, "Audio_Preamp1_Switch", "IN_ADC1");
    set_enum_ctl(adev->mixer, "Audio_Preamp2_Switch", "IN_ADC1");
    set_enum_ctl(adev->mixer, "Audio_PGA1_Setting", "18Db");
    set_enum_ctl(adev->mixer, "Audio_PGA2_Setting", "18Db");
}

static void disable_mic_route_locked(struct backdroid_audio_device *adev)
{
    if (!adev->mixer) return;
    set_enum_ctl(adev->mixer, "Audio_Preamp1_Switch", "OPEN");
    set_enum_ctl(adev->mixer, "Audio_Preamp2_Switch", "OPEN");
    set_enum_ctl(adev->mixer, "Audio_ADC_1_Switch", "Off");
    set_enum_ctl(adev->mixer, "Audio_ADC_2_Switch", "Off");
}

static int parse_routing_param(const char *kv, audio_devices_t *out_dev)
{
    if (!kv || !out_dev) return 0;
    const char *p = strstr(kv, "routing=");
    if (!p) return 0;
    char *end = NULL;
    unsigned long val = strtoul(p + 8, &end, 10);
    if (end == p + 8) return 0;
    *out_dev = (audio_devices_t)val;
    return 1;
}

static int open_out_pcm_locked(struct backdroid_stream_out *out)
{
    if (out->pcm) return 0;
    if (!out->dev->has_alsa) return -ENODEV;

    struct pcm_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.channels = 2;
    cfg.rate = out->sample_rate ? out->sample_rate : DEFAULT_SAMPLE_RATE;
    cfg.period_size = PCM_PERIOD_SIZE;
    cfg.period_count = PCM_PERIOD_COUNT;
    cfg.format = PCM_FORMAT_S16_LE;
    cfg.start_threshold = PCM_PERIOD_SIZE;
    cfg.stop_threshold = PCM_PERIOD_SIZE * PCM_PERIOD_COUNT;
    cfg.silence_threshold = 0;
    cfg.avail_min = 0;

    struct pcm *pcm = pcm_open(0, 0, PCM_OUT, &cfg);
    if (!pcm || !pcm_is_ready(pcm)) {
        ALOGW("pcm_open(0,0,PCM_OUT) rate=%u failed: %s",
              cfg.rate, pcm ? pcm_get_error(pcm) : "NULL");
        if (pcm) pcm_close(pcm);
        return -EIO;
    }

    out->pcm = pcm;
    pthread_mutex_lock(&out->dev->lock);
    apply_out_route_locked(out->dev, out->devices);
    pthread_mutex_unlock(&out->dev->lock);
    ALOGI("Opened ALSA playback pcmC0D0p (rate=%u ch=%u period=%ux%u)",
          cfg.rate, cfg.channels, cfg.period_size, cfg.period_count);
    return 0;
}

static void close_out_pcm_locked(struct backdroid_stream_out *out)
{
    if (out->pcm) {
        pcm_close(out->pcm);
        out->pcm = NULL;
        pthread_mutex_lock(&out->dev->lock);
        disable_out_amps_locked(out->dev);
        pthread_mutex_unlock(&out->dev->lock);
    }
}

static int open_in_pcm_locked(struct backdroid_stream_in *in)
{
    if (in->pcm) return 0;
    if (!in->dev->has_alsa || !in->dev->has_capture) return -ENODEV;

    unsigned int ch = (unsigned int)__builtin_popcount((unsigned int)in->channels);
    if (ch == 0) ch = 1;
    if (ch > 2) ch = 2;

    struct pcm_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.channels = ch;
    cfg.rate = in->sample_rate ? in->sample_rate : 16000;
    cfg.period_size = PCM_PERIOD_SIZE;
    cfg.period_count = PCM_PERIOD_COUNT;
    cfg.format = PCM_FORMAT_S16_LE;
    cfg.start_threshold = 0;
    cfg.stop_threshold = PCM_PERIOD_SIZE * PCM_PERIOD_COUNT;

    pthread_mutex_lock(&in->dev->lock);
    enable_mic_route_locked(in->dev);
    pthread_mutex_unlock(&in->dev->lock);

    struct pcm *pcm = pcm_open(0, 1, PCM_IN, &cfg);
    if (!pcm || !pcm_is_ready(pcm)) {
        ALOGW("pcm_open(0,1,PCM_IN) rate=%u ch=%u failed: %s",
              cfg.rate, cfg.channels, pcm ? pcm_get_error(pcm) : "NULL");
        if (pcm) pcm_close(pcm);
        pthread_mutex_lock(&in->dev->lock);
        disable_mic_route_locked(in->dev);
        pthread_mutex_unlock(&in->dev->lock);
        return -EIO;
    }

    in->pcm = pcm;
    ALOGI("Opened ALSA capture pcmC0D1c (rate=%u ch=%u)", cfg.rate, cfg.channels);
    return 0;
}

static void close_in_pcm_locked(struct backdroid_stream_in *in)
{
    if (in->pcm) {
        pcm_close(in->pcm);
        in->pcm = NULL;
        pthread_mutex_lock(&in->dev->lock);
        disable_mic_route_locked(in->dev);
        pthread_mutex_unlock(&in->dev->lock);
    }
}

/* ---- Output stream ---- */

static uint32_t out_get_sample_rate(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_out *)s)->sample_rate;
}

static int out_set_sample_rate(struct audio_stream *s, uint32_t rate)
{
    ((struct backdroid_stream_out *)s)->sample_rate = rate ? rate : DEFAULT_SAMPLE_RATE;
    return 0;
}

static size_t out_get_buffer_size(const struct audio_stream *s)
{
    (void)s;
    return OUT_BUFFER_BYTES;
}

static audio_channel_mask_t out_get_channels(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_out *)s)->channels;
}

static audio_format_t out_get_format(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_out *)s)->format;
}

static int out_set_format(struct audio_stream *s, audio_format_t fmt)
{
    ((struct backdroid_stream_out *)s)->format = fmt;
    return 0;
}

static int out_standby(struct audio_stream *s)
{
    struct backdroid_stream_out *out = (struct backdroid_stream_out *)s;
    pthread_mutex_lock(&out->lock);
    close_out_pcm_locked(out);
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_dump(const struct audio_stream *s, int fd)
{
    (void)s; (void)fd;
    return 0;
}

static audio_devices_t out_get_device(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_out *)s)->devices;
}

static int out_set_device(struct audio_stream *s, audio_devices_t dev)
{
    struct backdroid_stream_out *out = (struct backdroid_stream_out *)s;
    pthread_mutex_lock(&out->lock);
    out->devices = dev;
    if (out->pcm) {
        pthread_mutex_lock(&out->dev->lock);
        apply_out_route_locked(out->dev, dev);
        pthread_mutex_unlock(&out->dev->lock);
    }
    pthread_mutex_unlock(&out->lock);
    return 0;
}

static int out_set_parameters(struct audio_stream *s, const char *kv)
{
    struct backdroid_stream_out *out = (struct backdroid_stream_out *)s;
    audio_devices_t new_dev = 0;
    if (parse_routing_param(kv, &new_dev) && new_dev != 0) {
        pthread_mutex_lock(&out->lock);
        out->devices = new_dev;
        if (out->pcm) {
            pthread_mutex_lock(&out->dev->lock);
            apply_out_route_locked(out->dev, new_dev);
            pthread_mutex_unlock(&out->dev->lock);
        }
        pthread_mutex_unlock(&out->lock);
    }
    return 0;
}

static char *out_get_parameters(const struct audio_stream *s, const char *keys)
{
    (void)s; (void)keys;
    return strdup("");
}

static int out_add_audio_effect(const struct audio_stream *s, effect_handle_t e)
{
    (void)s; (void)e;
    return 0;
}

static int out_remove_audio_effect(const struct audio_stream *s, effect_handle_t e)
{
    (void)s; (void)e;
    return 0;
}

static uint32_t out_get_latency(const struct audio_stream_out *s)
{
    const struct backdroid_stream_out *out = (const struct backdroid_stream_out *)s;
    if (!out->sample_rate) return OUT_LATENCY_MS;
    return (uint32_t)((PCM_PERIOD_SIZE * PCM_PERIOD_COUNT * 1000ULL) / out->sample_rate);
}

static int out_set_volume(struct audio_stream_out *s, float left, float right)
{
    /* Return -ENOSYS so AudioFlinger applies smooth software PCM scaling. */
    (void)s; (void)left; (void)right;
    return -ENOSYS;
}

static ssize_t out_write(struct audio_stream_out *s, const void *buf, size_t bytes)
{
    struct backdroid_stream_out *out = (struct backdroid_stream_out *)s;
    size_t fsz = frame_size_bytes(out->format, out->channels);
    bool wrote_alsa = false;

    pthread_mutex_lock(&out->lock);
    if (out->dev->has_alsa && open_out_pcm_locked(out) == 0 && out->pcm) {
        int rc = pcm_write(out->pcm, buf, (unsigned int)bytes);
        if (rc == 0) {
            wrote_alsa = true;
        } else {
            ALOGW("pcm_write(%zu) failed: %s", bytes, pcm_get_error(out->pcm));
            close_out_pcm_locked(out);
        }
    }
    out->frames_written += (fsz > 0) ? (bytes / fsz) : 0;
    pthread_mutex_unlock(&out->lock);

    if (!wrote_alsa) {
        sleep_for_bytes(bytes, out->sample_rate, out->format, out->channels);
    }
    return (ssize_t)bytes;
}

static int out_get_render_position(const struct audio_stream_out *s, uint32_t *dsp_frames)
{
    if (dsp_frames) {
        *dsp_frames = (uint32_t)((const struct backdroid_stream_out *)s)->frames_written;
    }
    return 0;
}

static int out_get_next_write_timestamp(const struct audio_stream_out *s, int64_t *ts)
{
    (void)s;
    if (ts) *ts = 0;
    return -ENOSYS;
}

static int out_get_presentation_position(const struct audio_stream_out *s,
                                         uint64_t *frames, struct timespec *ts)
{
    if (frames) {
        *frames = ((const struct backdroid_stream_out *)s)->frames_written;
    }
    if (ts) {
        clock_gettime(CLOCK_MONOTONIC, ts);
    }
    return 0;
}

/* ---- Input stream ---- */

static uint32_t in_get_sample_rate(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_in *)s)->sample_rate;
}

static int in_set_sample_rate(struct audio_stream *s, uint32_t rate)
{
    ((struct backdroid_stream_in *)s)->sample_rate = rate ? rate : 16000;
    return 0;
}

static size_t in_get_buffer_size(const struct audio_stream *s)
{
    (void)s;
    return IN_BUFFER_BYTES;
}

static audio_channel_mask_t in_get_channels(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_in *)s)->channels;
}

static audio_format_t in_get_format(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_in *)s)->format;
}

static int in_set_format(struct audio_stream *s, audio_format_t fmt)
{
    ((struct backdroid_stream_in *)s)->format = fmt;
    return 0;
}

static int in_standby(struct audio_stream *s)
{
    struct backdroid_stream_in *in = (struct backdroid_stream_in *)s;
    pthread_mutex_lock(&in->lock);
    close_in_pcm_locked(in);
    pthread_mutex_unlock(&in->lock);
    return 0;
}

static int in_dump(const struct audio_stream *s, int fd)
{
    (void)s; (void)fd;
    return 0;
}

static audio_devices_t in_get_device(const struct audio_stream *s)
{
    return ((const struct backdroid_stream_in *)s)->devices;
}

static int in_set_device(struct audio_stream *s, audio_devices_t dev)
{
    ((struct backdroid_stream_in *)s)->devices = dev;
    return 0;
}

static int in_set_parameters(struct audio_stream *s, const char *kv)
{
    (void)s; (void)kv;
    return 0;
}

static char *in_get_parameters(const struct audio_stream *s, const char *keys)
{
    (void)s; (void)keys;
    return strdup("");
}

static int in_add_audio_effect(const struct audio_stream *s, effect_handle_t e)
{
    (void)s; (void)e;
    return 0;
}

static int in_remove_audio_effect(const struct audio_stream *s, effect_handle_t e)
{
    (void)s; (void)e;
    return 0;
}

static int in_set_gain(struct audio_stream_in *s, float gain)
{
    (void)s; (void)gain;
    return 0;
}

static ssize_t in_read(struct audio_stream_in *s, void *buf, size_t bytes)
{
    struct backdroid_stream_in *in = (struct backdroid_stream_in *)s;
    bool read_alsa = false;

    pthread_mutex_lock(&in->lock);
    if (in->dev->has_alsa && in->dev->has_capture && open_in_pcm_locked(in) == 0 && in->pcm) {
        int rc = pcm_read(in->pcm, buf, (unsigned int)bytes);
        if (rc == 0) {
            read_alsa = true;
            if (in->dev->mic_mute && buf && bytes > 0) {
                memset(buf, 0, bytes);
            }
        } else {
            ALOGW("pcm_read(%zu) failed: %s", bytes, pcm_get_error(in->pcm));
            close_in_pcm_locked(in);
        }
    }
    pthread_mutex_unlock(&in->lock);

    if (!read_alsa) {
        if (buf && bytes > 0) {
            memset(buf, 0, bytes);
        }
        sleep_for_bytes(bytes, in->sample_rate, in->format, in->channels);
    }
    return (ssize_t)bytes;
}

static uint32_t in_get_input_frames_lost(struct audio_stream_in *s)
{
    (void)s;
    return 0;
}

/* ---- Audio HW device ---- */

static uint32_t adev_get_supported_devices(const struct audio_hw_device *dev)
{
    (void)dev;
    return AUDIO_DEVICE_OUT_EARPIECE |
           AUDIO_DEVICE_OUT_SPEAKER |
           AUDIO_DEVICE_OUT_WIRED_HEADSET |
           AUDIO_DEVICE_OUT_WIRED_HEADPHONE |
           AUDIO_DEVICE_IN_BUILTIN_MIC |
           AUDIO_DEVICE_IN_WIRED_HEADSET;
}

static int adev_init_check(const struct audio_hw_device *dev)
{
    (void)dev;
    return 0;
}

static int adev_set_voice_volume(struct audio_hw_device *dev, float vol)
{
    (void)dev; (void)vol;
    return 0;
}

static int adev_set_master_volume(struct audio_hw_device *dev, float vol)
{
    ((struct backdroid_audio_device *)dev)->master_volume = vol;
    return 0;
}

static int adev_get_master_volume(struct audio_hw_device *dev, float *vol)
{
    if (vol) *vol = ((const struct backdroid_audio_device *)dev)->master_volume;
    return 0;
}

static int adev_set_mode(struct audio_hw_device *dev, audio_mode_t mode)
{
    ((struct backdroid_audio_device *)dev)->mode = mode;
    return 0;
}

static int adev_set_mic_mute(struct audio_hw_device *dev, bool state)
{
    ((struct backdroid_audio_device *)dev)->mic_mute = state;
    return 0;
}

static int adev_get_mic_mute(const struct audio_hw_device *dev, bool *state)
{
    if (state) *state = ((const struct backdroid_audio_device *)dev)->mic_mute;
    return 0;
}

static int adev_set_parameters(struct audio_hw_device *dev, const char *kv)
{
    (void)dev; (void)kv;
    return 0;
}

static char *adev_get_parameters(const struct audio_hw_device *dev, const char *keys)
{
    (void)dev; (void)keys;
    return strdup("");
}

static size_t adev_get_input_buffer_size(const struct audio_hw_device *dev,
                                         const struct audio_config *config)
{
    (void)dev; (void)config;
    return IN_BUFFER_BYTES;
}

static int adev_open_output_stream(struct audio_hw_device *dev,
                                   audio_io_handle_t handle,
                                   audio_devices_t devices,
                                   audio_output_flags_t flags,
                                   struct audio_config *config,
                                   struct audio_stream_out **stream_out)
{
    (void)handle; (void)flags;
    if (!stream_out) return -EINVAL;

    struct backdroid_stream_out *out =
        (struct backdroid_stream_out *)calloc(1, sizeof(*out));
    if (!out) return -ENOMEM;

    pthread_mutex_init(&out->lock, NULL);
    out->dev = (struct backdroid_audio_device *)dev;
    out->devices = devices ? devices : AUDIO_DEVICE_OUT_SPEAKER;
    out->sample_rate = (config && config->sample_rate == 48000) ? 48000 : DEFAULT_SAMPLE_RATE;
    out->channels = AUDIO_CHANNEL_OUT_STEREO;
    out->format = AUDIO_FORMAT_PCM_16_BIT;

    if (config) {
        config->sample_rate = out->sample_rate;
        config->channel_mask = out->channels;
        config->format = out->format;
    }

    out->stream.common.get_sample_rate = out_get_sample_rate;
    out->stream.common.set_sample_rate = out_set_sample_rate;
    out->stream.common.get_buffer_size = out_get_buffer_size;
    out->stream.common.get_channels = out_get_channels;
    out->stream.common.get_format = out_get_format;
    out->stream.common.set_format = out_set_format;
    out->stream.common.standby = out_standby;
    out->stream.common.dump = out_dump;
    out->stream.common.get_device = out_get_device;
    out->stream.common.set_device = out_set_device;
    out->stream.common.set_parameters = out_set_parameters;
    out->stream.common.get_parameters = out_get_parameters;
    out->stream.common.add_audio_effect = out_add_audio_effect;
    out->stream.common.remove_audio_effect = out_remove_audio_effect;

    out->stream.get_latency = out_get_latency;
    out->stream.set_volume = out_set_volume;
    out->stream.write = out_write;
    out->stream.get_render_position = out_get_render_position;
    out->stream.get_next_write_timestamp = out_get_next_write_timestamp;
    out->stream.get_presentation_position = out_get_presentation_position;

    *stream_out = &out->stream;
    return 0;
}

static void adev_close_output_stream(struct audio_hw_device *dev,
                                     struct audio_stream_out *stream_out)
{
    (void)dev;
    struct backdroid_stream_out *out = (struct backdroid_stream_out *)stream_out;
    if (!out) return;
    pthread_mutex_lock(&out->lock);
    close_out_pcm_locked(out);
    pthread_mutex_unlock(&out->lock);
    pthread_mutex_destroy(&out->lock);
    free(out);
}

static int adev_open_input_stream(struct audio_hw_device *dev,
                                  audio_io_handle_t handle,
                                  audio_devices_t devices,
                                  struct audio_config *config,
                                  struct audio_stream_in **stream_in)
{
    (void)handle;
    if (!stream_in) return -EINVAL;

    struct backdroid_stream_in *in =
        (struct backdroid_stream_in *)calloc(1, sizeof(*in));
    if (!in) return -ENOMEM;

    pthread_mutex_init(&in->lock, NULL);
    in->dev = (struct backdroid_audio_device *)dev;
    in->devices = devices ? devices : AUDIO_DEVICE_IN_BUILTIN_MIC;
    in->sample_rate = (config && config->sample_rate) ? config->sample_rate : 16000;
    in->channels = (config && config->channel_mask) ? config->channel_mask : AUDIO_CHANNEL_IN_MONO;
    in->format = AUDIO_FORMAT_PCM_16_BIT;

    if (config) {
        config->sample_rate = in->sample_rate;
        config->channel_mask = in->channels;
        config->format = in->format;
    }

    in->stream.common.get_sample_rate = in_get_sample_rate;
    in->stream.common.set_sample_rate = in_set_sample_rate;
    in->stream.common.get_buffer_size = in_get_buffer_size;
    in->stream.common.get_channels = in_get_channels;
    in->stream.common.get_format = in_get_format;
    in->stream.common.set_format = in_set_format;
    in->stream.common.standby = in_standby;
    in->stream.common.dump = in_dump;
    in->stream.common.get_device = in_get_device;
    in->stream.common.set_device = in_set_device;
    in->stream.common.set_parameters = in_set_parameters;
    in->stream.common.get_parameters = in_get_parameters;
    in->stream.common.add_audio_effect = in_add_audio_effect;
    in->stream.common.remove_audio_effect = in_remove_audio_effect;

    in->stream.set_gain = in_set_gain;
    in->stream.read = in_read;
    in->stream.get_input_frames_lost = in_get_input_frames_lost;

    *stream_in = &in->stream;
    return 0;
}

static void adev_close_input_stream(struct audio_hw_device *dev,
                                    struct audio_stream_in *stream_in)
{
    (void)dev;
    struct backdroid_stream_in *in = (struct backdroid_stream_in *)stream_in;
    if (!in) return;
    pthread_mutex_lock(&in->lock);
    close_in_pcm_locked(in);
    pthread_mutex_unlock(&in->lock);
    pthread_mutex_destroy(&in->lock);
    free(in);
}

static int adev_dump(const struct audio_hw_device *dev, int fd)
{
    (void)dev; (void)fd;
    return 0;
}

static int adev_set_master_mute(struct audio_hw_device *dev, bool mute)
{
    ((struct backdroid_audio_device *)dev)->master_mute = mute;
    return 0;
}

static int adev_get_master_mute(struct audio_hw_device *dev, bool *mute)
{
    if (mute) *mute = ((const struct backdroid_audio_device *)dev)->master_mute;
    return 0;
}

static int adev_close(struct hw_device_t *device)
{
    struct backdroid_audio_device *adev = (struct backdroid_audio_device *)device;
    if (adev) {
        pthread_mutex_lock(&adev->lock);
        disable_out_amps_locked(adev);
        disable_mic_route_locked(adev);
        if (adev->mixer) {
            mixer_close(adev->mixer);
            adev->mixer = NULL;
        }
        pthread_mutex_unlock(&adev->lock);
        pthread_mutex_destroy(&adev->lock);
        free(adev);
    }
    return 0;
}

static int adev_open(const hw_module_t *module, const char *name, hw_device_t **device)
{
    if (!name || strcmp(name, AUDIO_HARDWARE_INTERFACE) != 0)
        return -EINVAL;

    struct backdroid_audio_device *adev =
        (struct backdroid_audio_device *)calloc(1, sizeof(*adev));
    if (!adev) return -ENOMEM;

    pthread_mutex_init(&adev->lock, NULL);
    adev->master_volume = 1.0f;
    adev->mode = AUDIO_MODE_NORMAL;

    if (access("/dev/snd/pcmC0D0p", R_OK | W_OK) == 0) {
        adev->mixer = mixer_open(0);
        adev->has_alsa = (adev->mixer != NULL);
        adev->has_capture = adev->has_alsa && (access("/dev/snd/pcmC0D1c", R_OK | W_OK) == 0);
        if (adev->has_alsa) {
            ALOGI("BackDroid TinyALSA primary audio HAL active (mt-snd-card card=0 capture=%d)",
                  adev->has_capture ? 1 : 0);
        } else {
            ALOGW("pcmC0D0p exists but mixer_open(0) failed; using timed null PCM fallback");
        }
    } else {
        ALOGI("BackDroid primary audio HAL opened in null PCM fallback mode (no /dev/snd/pcmC0D0p)");
    }

    adev->device.common.tag = HARDWARE_DEVICE_TAG;
    adev->device.common.version = AUDIO_DEVICE_API_VERSION_2_0;
    adev->device.common.module = (struct hw_module_t *)module;
    adev->device.common.close = adev_close;

    adev->device.get_supported_devices = adev_get_supported_devices;
    adev->device.init_check = adev_init_check;
    adev->device.set_voice_volume = adev_set_voice_volume;
    adev->device.set_master_volume = adev_set_master_volume;
    adev->device.get_master_volume = adev_get_master_volume;
    adev->device.set_mode = adev_set_mode;
    adev->device.set_mic_mute = adev_set_mic_mute;
    adev->device.get_mic_mute = adev_get_mic_mute;
    adev->device.set_parameters = adev_set_parameters;
    adev->device.get_parameters = adev_get_parameters;
    adev->device.get_input_buffer_size = adev_get_input_buffer_size;
    adev->device.open_output_stream = adev_open_output_stream;
    adev->device.close_output_stream = adev_close_output_stream;
    adev->device.open_input_stream = adev_open_input_stream;
    adev->device.close_input_stream = adev_close_input_stream;
    adev->device.dump = adev_dump;
    adev->device.set_master_mute = adev_set_master_mute;
    adev->device.get_master_mute = adev_get_master_mute;

    *device = &adev->device.common;
    return 0;
}

static struct hw_module_methods_t hal_module_methods = {
    .open = adev_open,
};

struct audio_module HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = AUDIO_MODULE_API_VERSION_0_1,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = AUDIO_HARDWARE_MODULE_ID,
        .name = "BackDroid TinyALSA Primary Audio HAL",
        .author = "BackDroid Contributors",
        .methods = &hal_module_methods,
    },
};
