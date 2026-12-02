#ifndef SCRAN_PIPEWIRES_H
#define SCRAN_PIPEWIRES_H


#include <pipewire/pipewire.h>
#include <spa/param/format-types.h>

#include "state.h"


#define SCRAN_PIPEWIRE_N_CHANNELS 2
#define SCRAN_PIPEWIRE_CHANNEL_POSITIONS { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR }
#define SCRAN_AV_CHANNEL_LAYOUT AV_CHANNEL_LAYOUT_STEREO
#define SCRAN_PIPEWIRE_SAMPLE_RATE 48000


void scran_pipewire_prepare(int epoll_fd);
enum AVSampleFormat scran_pipewire_select_sample_format(const enum AVSampleFormat *supported_formats);
bool scran_pipewire_attach(struct scran_output *output, enum AVSampleFormat sample_format);
void scran_pipewire_detach(struct scran_output *output);
bool scran_pipewire_is_active(void);

bool scran_pipewire_update(int fd_ready);


#endif
