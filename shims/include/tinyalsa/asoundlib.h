/*
 * Minimal TinyALSA header matching AOSP KitKat/Jelly Bean libtinyalsa.so ABI.
 * struct pcm_config is exactly 36 bytes (9 x 32-bit fields, no silence_size).
 */

#ifndef BACKDROID_TINYALSA_ASOUNDLIB_H
#define BACKDROID_TINYALSA_ASOUNDLIB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PCM_OUT 0x00000000
#define PCM_IN  0x10000000

enum pcm_format {
    PCM_FORMAT_S16_LE = 0,
    PCM_FORMAT_S32_LE,
    PCM_FORMAT_S8,
    PCM_FORMAT_S24_LE,
    PCM_FORMAT_MAX,
};

struct pcm_config {
    unsigned int channels;
    unsigned int rate;
    unsigned int period_size;
    unsigned int period_count;
    enum pcm_format format;
    unsigned int start_threshold;
    unsigned int stop_threshold;
    unsigned int silence_threshold;
    unsigned int avail_min;
};

struct pcm;
struct mixer;
struct mixer_ctl;

struct pcm *pcm_open(unsigned int card, unsigned int device,
                     unsigned int flags, struct pcm_config *config);
int pcm_close(struct pcm *pcm);
int pcm_is_ready(struct pcm *pcm);
int pcm_write(struct pcm *pcm, const void *data, unsigned int count);
int pcm_read(struct pcm *pcm, void *data, unsigned int count);
unsigned int pcm_get_buffer_size(struct pcm *pcm);
const char *pcm_get_error(struct pcm *pcm);

struct mixer *mixer_open(unsigned int card);
void mixer_close(struct mixer *mixer);
struct mixer_ctl *mixer_get_ctl_by_name(struct mixer *mixer, const char *name);
int mixer_ctl_set_value(struct mixer_ctl *ctl, unsigned int id, int value);
int mixer_ctl_set_enum_by_string(struct mixer_ctl *ctl, const char *string);

#ifdef __cplusplus
}
#endif

#endif /* BACKDROID_TINYALSA_ASOUNDLIB_H */
