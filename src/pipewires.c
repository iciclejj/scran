#include <stdbool.h>
#include <sys/epoll.h>
#include <assert.h>
#include <stdatomic.h>
#include <sys/eventfd.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/buffer/meta.h>
#include <spa/utils/ringbuffer.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/mathematics.h>

#include "state-util.h"
#include "state.h"
#include "pipewires.h"
#include "capture.h"
#include "print.h"
#include "util/lib-interop.h"


// Mask of `struct scran_output`
typedef uint64_t output_mask_t;
_Static_assert(MAX_OUTPUTS <= 64, "max outputs must fit in mask");

#define RING_N_SAMPLES 65536
// Dividing by a sane minimum chunk size in samples. Theoretically it can be
// as low as 4 samples, so the bounds checks must account for this.
#define RING_N_CHUNKS (RING_N_SAMPLES / 32)

#define IS_POW_2(n) ((n) > 0 && ((n) & ((n) - 1)) == 0)
_Static_assert(IS_POW_2(RING_N_SAMPLES) && IS_POW_2(RING_N_CHUNKS), "arithmetic assumes power of 2 buffer sizes");

static inline uint32_t
sample_buffer_i_samples_buf(uint32_t ring_pos) {
    return ring_pos & (RING_N_SAMPLES - 1);
}
static inline uint32_t
sample_buffer_i_chunks_buf(uint32_t ring_pos) {
    return ring_pos & (RING_N_CHUNKS - 1);
}

static struct {
    struct pw_loop       *loop;
    struct pw_stream     *stream;
    struct pw_context    *ctx;
    struct pw_core       *core;
    struct spa_hook       stream_listener;
    enum spa_audio_format format;
    int loop_fd;
    int event_fd;
    int epoll_fd;
    bool pw_inited; // state of pw_init()/pw_deinit().

    bool capturing;
    output_mask_t locks;
} m_state = {
    .epoll_fd = -1,
    .loop_fd = -1,
    .event_fd = -1,
    .format = SPA_AUDIO_FORMAT_UNKNOWN,
};

// chunks.ring's head MUST be incremented after all other data has been
// pushed, since it is used as a thread-safe signal that a new chunk is
// available.
//
// Keep this out of m_state and with no initializers to keep the buffer in .bss
// and out of the compiled binary's .data.
static struct sample_buffer {
    struct {
        // Indexed in samples per channel (FFmpeg's nb_samples)
        struct spa_ringbuffer ring;
        // Planar:      float[N_CHANNELS][RING_N_SAMPLES]
        // Interleaved: (float*N_CHANNELS)[RING_N_SAMPLES]
        float buf[SCRAN_PIPEWIRE_N_CHANNELS * RING_N_SAMPLES];
    } samples;

    struct {
        struct spa_ringbuffer ring;
        struct sample_buffer_chunk {
            int64_t  pts;
            uint32_t n_samples;
        } buf[RING_N_CHUNKS];
    } chunks;

} m_sample_buffer;

static inline output_mask_t
get_output_mask(struct scran_output *output) {
    return (output_mask_t)1 << get_output_array_index(output);
}

static inline uint32_t
get_n_planes() {
    switch (m_state.format) {
    case SPA_AUDIO_FORMAT_F32:
        return 1;
    case SPA_AUDIO_FORMAT_F32P:
        return SCRAN_PIPEWIRE_N_CHANNELS;
    default:
        // TODO: print?
        assert(false && "unsupported format");
        return 0;
    }
}

static inline void
sample_buffer_init() {
    spa_ringbuffer_init(&m_sample_buffer.samples.ring);
    spa_ringbuffer_init(&m_sample_buffer.chunks.ring);
}

static inline int64_t
samples_to_nsec(uint32_t n_samples) {
    return av_rescale(n_samples, NSEC_PER_SEC, SCRAN_PIPEWIRE_SAMPLE_RATE);
}

static inline int64_t
nsec_to_samples(int64_t nsec) {
    return av_rescale(nsec, SCRAN_PIPEWIRE_SAMPLE_RATE, NSEC_PER_SEC);
}

// TODO: take frame_size for an assert or otherwise ensure it's synced?
static void
sample_buffer_read_samples(uint8_t *const *dst_planes, size_t dst_sample_offset, uint32_t sample_ring_offset, uint32_t n_samples) {
    struct sample_buffer *sb = &m_sample_buffer;

    uint32_t samples_ring_tail;
    uint32_t samples_filled = spa_ringbuffer_get_read_index(&sb->samples.ring, &samples_ring_tail);
    samples_ring_tail += sample_ring_offset;
    samples_filled -= sample_ring_offset;

    // TODO: Return bool instead to be safe?
    assert(samples_filled >= n_samples);

    const uint32_t samples_buf_tail = sample_buffer_i_samples_buf(samples_ring_tail);

    const uint32_t n_planes = get_n_planes();
    const uint32_t sample_stride = sizeof(float) * (SCRAN_PIPEWIRE_N_CHANNELS / n_planes);
    assert(n_planes == 1 || n_planes == SCRAN_PIPEWIRE_N_CHANNELS);

    for (uint32_t p = 0; p < n_planes; ++p) {
        spa_ringbuffer_read_data(
            &sb->samples.ring,
            sb->samples.buf + p * RING_N_SAMPLES,
            RING_N_SAMPLES * sample_stride,
            samples_buf_tail * sample_stride,
            dst_planes[p] + dst_sample_offset * sample_stride,
            n_samples * sample_stride
        );
    }
}

static const struct sample_buffer_chunk *
sample_buffer_borrow_chunk(uint32_t chunks_ring_tail_offset) {
    struct sample_buffer *sb = &m_sample_buffer;

    uint32_t chunks_ring_tail;
    const uint32_t chunks_filled = spa_ringbuffer_get_read_index(&sb->chunks.ring, &chunks_ring_tail);
    (void)chunks_filled;
    assert(chunks_filled && chunks_ring_tail_offset < chunks_filled);

    return &sb->chunks.buf[sample_buffer_i_chunks_buf(chunks_ring_tail + chunks_ring_tail_offset)];
}

static bool
sample_buffer_push(const float *const *planes, int64_t pts, uint32_t n_samples) {
    struct sample_buffer *sb = &m_sample_buffer;

    uint32_t chunks_ring_head;
    uint32_t samples_ring_head;
    const uint32_t chunks_filled  = spa_ringbuffer_get_write_index(&sb->chunks.ring, &chunks_ring_head);
    const uint32_t samples_filled = spa_ringbuffer_get_write_index(&sb->samples.ring, &samples_ring_head);

    if (chunks_filled == RING_N_CHUNKS || samples_filled + n_samples > RING_N_SAMPLES) {
        return false;
    }

    const uint32_t chunks_buf_head  = sample_buffer_i_chunks_buf(chunks_ring_head);
    const uint32_t samples_buf_head = sample_buffer_i_samples_buf(samples_ring_head);

    const uint32_t n_planes = get_n_planes();
    const uint32_t sample_stride = sizeof(float) * (SCRAN_PIPEWIRE_N_CHANNELS / n_planes);
    assert(n_planes == 1 || n_planes == SCRAN_PIPEWIRE_N_CHANNELS);

    for (uint32_t p = 0; p < n_planes; ++p) {
        spa_ringbuffer_write_data(
            &sb->samples.ring,
            sb->samples.buf + p * RING_N_SAMPLES,
            RING_N_SAMPLES * sample_stride,
            samples_buf_head * sample_stride,
            planes[p],
            n_samples * sample_stride
        );
    }
    spa_ringbuffer_write_update(&sb->samples.ring, samples_ring_head + n_samples);

    sb->chunks.buf[chunks_buf_head].pts       = pts;
    sb->chunks.buf[chunks_buf_head].n_samples = n_samples;
    // MUST BE LAST (see struct sample_buffer).
    spa_ringbuffer_write_update(&sb->chunks.ring, chunks_ring_head + 1);

    return true;
}

static inline bool
sample_buffer_pop(uint32_t n_chunks) {
    struct sample_buffer *sb = &m_sample_buffer;

    uint32_t chunks_ring_tail;
    uint32_t samples_ring_tail;
    const uint32_t chunks_filled  = spa_ringbuffer_get_read_index(&sb->chunks.ring, &chunks_ring_tail);
    const uint32_t samples_filled = spa_ringbuffer_get_read_index(&sb->samples.ring, &samples_ring_tail);
    (void)samples_filled;

    if (chunks_filled < n_chunks) {
        assert(false);
        return false;
    }

    while (n_chunks--) {
        samples_ring_tail += sb->chunks.buf[sample_buffer_i_chunks_buf(chunks_ring_tail++)].n_samples;
        spa_ringbuffer_read_update(&sb->chunks.ring, chunks_ring_tail);
        spa_ringbuffer_read_update(&sb->samples.ring, samples_ring_tail);
    }

    return true;
}

bool
scran_pipewire_is_active()
{
    return m_state.pw_inited;
}


static const enum AVSampleFormat m_supported_formats[] = {
    [0] = AV_SAMPLE_FMT_FLTP, // Default if the encoder accepts any format
    AV_SAMPLE_FMT_FLT,
};

// encoder_formats == NULL means any format is accepted.
// encoder_formats is terminated by AV_SAMPLE_FMT_NONE
//     See avcodec_get_supported_config()
//
// Returns AV_SAMPLE_FMT_NONE if none of encoder_formats can be captured.
enum AVSampleFormat
scran_pipewire_select_sample_format(const enum AVSampleFormat *encoder_formats)
{
    if (!encoder_formats) {
        return m_supported_formats[0];
    }

    for (const enum AVSampleFormat *enc_fmt = encoder_formats; *enc_fmt != AV_SAMPLE_FMT_NONE; ++enc_fmt) {
        for (size_t i = 0; i < ARRAY_LEN(m_supported_formats); ++i) {
            if (*enc_fmt == m_supported_formats[i]) {
                return *enc_fmt;
            }
        }
    }

    return AV_SAMPLE_FMT_NONE;
}


// WARNING: Only use realtime-safe operations if this runs on a
// PW_STREAM_FLAG_RT_PROCESS thread!
//   - TODO: Push error log messages to a thread-safe buffer so we can print
//     relevant error messages on our main thread.
static void
on_process(void *data)
{
    struct pw_buffer *pw_buf = pw_stream_dequeue_buffer(m_state.stream);
    if (!pw_buf) {
        return;
    }
    struct spa_buffer      *spa_buf     = pw_buf->buffer;
    struct spa_meta_header *meta_header = spa_buffer_find_meta_data(spa_buf, SPA_META_Header, sizeof(*meta_header));

    uint32_t n_samples;
    switch (m_state.format) {
    case SPA_AUDIO_FORMAT_F32:
        assert(spa_buf->n_datas == 1);
        n_samples = spa_buf->datas[0].chunk->size / (sizeof(float) * SCRAN_PIPEWIRE_N_CHANNELS);
        break;
    case SPA_AUDIO_FORMAT_F32P:
        assert(spa_buf->n_datas == SCRAN_PIPEWIRE_N_CHANNELS);
        n_samples = spa_buf->datas[0].chunk->size / sizeof(float);
        break;
    default:
        assert(false && "unsupported format");
        goto done;
    }

    const float *planes[SCRAN_PIPEWIRE_N_CHANNELS];
    for (uint32_t i = 0; i < spa_buf->n_datas; ++i) {
        float *samples = spa_buf->datas[i].data;
        if (!samples) {
            goto done;
        }
        planes[i] = samples;
    }

    // XXX: Cast overflows at ~292 years uptime.
    const int64_t pts = (meta_header != NULL) ? meta_header->pts : (int64_t)pw_buf->time;

    if (!sample_buffer_push(planes, pts, n_samples)) {
        goto done;
    }
    eventfd_write(m_state.event_fd, 1);

done:
    pw_stream_queue_buffer(m_state.stream, pw_buf);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .process = on_process,
};


void
scran_pipewire_prepare(int epoll_fd)
{
    m_state.epoll_fd = epoll_fd;
}


// Stops capture and destroys all pipewire state.
static void
destroy()
{
    if (m_state.stream) {
        // Gracefully removes and deactivates data loop (PW_STREAM_FLAG_RT_PROCESS) callbacks.
        spa_hook_remove(&m_state.stream_listener);
        spa_zero(m_state.stream_listener);

        pw_stream_disconnect(m_state.stream);
        pw_stream_destroy(m_state.stream);
        m_state.stream = NULL;
    }

    if (m_state.core) {
        pw_core_disconnect(m_state.core);
        m_state.core = NULL;
    }

    if (m_state.ctx) {
        pw_context_destroy(m_state.ctx);
        m_state.ctx = NULL;
    }

    if (m_state.loop_fd != -1) {
        epoll_ctl(m_state.epoll_fd, EPOLL_CTL_DEL, m_state.loop_fd, NULL);
        m_state.loop_fd  = -1;
    }

    if (m_state.loop) {
        pw_loop_leave(m_state.loop);
        pw_loop_destroy(m_state.loop);
        m_state.loop  = NULL;
    }

    if (m_state.event_fd != -1) {
        epoll_ctl(m_state.epoll_fd, EPOLL_CTL_DEL, m_state.event_fd, NULL);
        close(m_state.event_fd);
        m_state.event_fd  = -1;
    }

    if (m_state.pw_inited) {
        pw_deinit();
        m_state.pw_inited = false;
    }

    m_state.capturing = false;
}

static bool
add_to_epoll(int fd)
{
    assert(fd != -1);
    assert(m_state.epoll_fd != -1);

    struct epoll_event epoll_event = {
        .events = EPOLLIN,
        .data.fd = fd
    };
    if (epoll_ctl(m_state.epoll_fd, EPOLL_CTL_ADD, fd, &epoll_event) < 0) {
        eprintf("WARNING: %s: Failed to add fd to epoll: %s\n", __FILE__, strerror(errno));
        return false;
    }

    return true;
}

// scran_pipewire_prepare() must be called first to set epoll fd.
// scran_pipewire_detach()/destroy() cleans up.
//
// On failure, returns false and cleans up after itself.
static bool
start(enum spa_audio_format format)
{
    if (m_state.capturing) {
        if (m_state.format != format) {
            eprintf("Error: %s:%s() got different format than the previous call\n", __FILE__, __func__);
            return false;
        }
        return true;
    }

    if (!m_state.pw_inited) {
        pw_init(NULL, NULL);
        m_state.pw_inited = true;
    }

    m_state.loop = pw_loop_new(NULL);
    if (!m_state.loop) {
        eprintf("WARNING: Failed to create PipeWire loop\n");
        goto fail;
    }
    pw_loop_enter(m_state.loop);
    m_state.loop_fd = pw_loop_get_fd(m_state.loop);
    if (!add_to_epoll(m_state.loop_fd)) {
        goto fail;
    }

    // Needs EFD_NONBLOCK if used in PW_STREAM_FLAG_RT_PROCESS loops.
    m_state.event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (m_state.event_fd == -1) {
        eprintf("WARNING: Failed to create eventfd for pipewire loop: %s.\n", strerror(errno));
        goto fail;
    }
    if (!add_to_epoll(m_state.event_fd)) {
        goto fail;
    }

    m_state.ctx = pw_context_new(m_state.loop, NULL, 0);
    if (!m_state.ctx) {
        eprintf("WARNING: Failed to create PipeWire context: %s\n", strerror(errno));
        goto fail;
    }

    m_state.core = pw_context_connect(m_state.ctx , NULL, 0);
    if (!m_state.core) {
        eprintf("WARNING: Failed to connect to PipeWire daemon: %s\n", strerror(errno));
        goto fail;
    }

    // NOTE: pw_stream takes ownership of this. Don't free.
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE         , "Audio"  ,
        PW_KEY_MEDIA_CATEGORY     , "Capture",
        PW_KEY_MEDIA_ROLE         , "Screen" ,
        PW_KEY_STREAM_CAPTURE_SINK, "true"   ,
        NULL
    );
    if (!props) {
        eprintf("WARNING: Failed to allocate PipeWire stream properties\n");
        goto fail;
    }
    m_state.stream = pw_stream_new(m_state.core, "scran-audio-capture", props);
    if (!m_state.stream) {
        eprintf("WARNING: Failed to create PipeWire stream\n");
        goto fail;
    }
    pw_stream_add_listener(m_state.stream, &m_state.stream_listener, &stream_events, NULL);

    m_state.format = format;

    // Connect the stream
    {
        sample_buffer_init();

        uint8_t buffer[1024];
        struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
        const struct spa_pod *params[] =  {
            spa_format_audio_raw_build(
                &builder,
                SPA_PARAM_EnumFormat,
                &(struct spa_audio_info_raw){
                    .format   = format,
                    .rate     = SCRAN_PIPEWIRE_SAMPLE_RATE,
                    .channels = SCRAN_PIPEWIRE_N_CHANNELS,
                    .position = SCRAN_PIPEWIRE_CHANNEL_POSITIONS
                }
            )
        };
        int err = pw_stream_connect(
            m_state.stream,
            SPA_DIRECTION_INPUT,
            PW_ID_ANY,
            PW_STREAM_FLAG_AUTOCONNECT
            | PW_STREAM_FLAG_MAP_BUFFERS
            // PW_STREAM_FLAG_RT_PROCESS automatically creates the required
            // realtime data-loop thread for us.
            | PW_STREAM_FLAG_RT_PROCESS,
            params,
            sizeof(params) / sizeof(params[0])
        );
        if (err < 0) {
            eprintf("Error: Failed to connect pipewire stream (%d: %s).\n", err, strerror(-err));
            goto fail;
        }
        DEBUG("Pipewire stream connected.\n");
    }

    m_state.capturing = true;
    return true;

fail:
    destroy();
    return false;
}


// sample_format must come from scran_pipewire_select_sample_format().
bool
scran_pipewire_attach(struct scran_output *output, enum AVSampleFormat sample_format)
{
    if (!start(ffmpeg_sample_format_to_pipewire(sample_format))) {
        return false;
    }

    const output_mask_t output_mask = get_output_mask(output);

    assert(!(m_state.locks & output_mask));
    m_state.locks |= output_mask;

    return true;
}

// **Never** call this from within a pipewire callback unless you can guarantee
// that the pipewire state will not get reset.
void
scran_pipewire_detach(struct scran_output *output)
{
    const output_mask_t output_mask = get_output_mask(output);

    assert(m_state.locks & output_mask);
    m_state.locks &= ~output_mask;

    if (!m_state.locks) {
        destroy();
    }
}

static inline uint32_t
get_avframe_free_sample_count(struct ffmpeg_audio_context *audio) {
    assert(audio->frame->nb_samples > 0);
    return audio->frame->nb_samples - audio->frame_samples_count;
}

static bool
encode_audio_frame_if_ready(struct scran_output *output)
{
    int ret;
    struct ffmpeg_audio_context *audio = &output->capture.ffmpeg_ctx.audio;

    if (get_avframe_free_sample_count(audio)) {
        return true;
    }

    ret = avcodec_send_frame(audio->codec_ctx, audio->frame);
    if (ret < 0) {
        eprintf("Error: avcodec_send_frame: %s\n", av_err2str(ret));
        return false;
    }
    while (ret >= 0) {
        ret = avcodec_receive_packet(audio->codec_ctx, audio->packet);
        if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN)) {
            break;
        } else if (ret < 0) {
            eprintf("Error: avcodec_receive_packet: %s\n", av_err2str(ret));
            return false;
        }
        if (!capture_video_write_audio_packet(output, audio->packet)) {
            return false;
        }
    }
    audio->frame_samples_count = 0;

    ret = av_frame_make_writable(audio->frame);
    if (ret < 0) {
        eprintf("Error: av_frame_make_writable(): %s\n", av_err2str(ret));
        return false;
    }
    audio->frame->pts += samples_to_nsec(audio->frame->nb_samples);

    return true;
}

static bool
handle_main_loop_fd_ready()
{
    int err = pw_loop_iterate(m_state.loop, 0);
    if (err < 0) {
        eprintf("Error: Failed to iterate pipewire loop: %s\n", strerror(-err));
        FOR_EACH_OUTPUT(i, output) {
            if ((get_output_mask(output) & m_state.locks)
                && capture_video_is_live(output)
            ) {
                output->capture.ffmpeg_ctx.failure_mask |= SCRAN_VIDEO_FAILURE_AUDIO_STREAM;
                capture_video_request_stop(output);
            }
        }
        return false;
    }
    return true;
}

static bool
handle_data_loop_fd_ready()
{
    eventfd_t n_chunks_ready;
    if (eventfd_read(m_state.event_fd, &n_chunks_ready) == -1) {
        // TODO: print/handle error?
        return false;
    }
    assert(n_chunks_ready);

    struct sample_buffer *sb = &m_sample_buffer;

    uint32_t chunks_ring_tail;
    const uint32_t chunks_filled = spa_ringbuffer_get_read_index(&sb->chunks.ring, &chunks_ring_tail);
    if (!chunks_filled) {
        // Reachable if the last chunk was pushed between the above
        // eventfd_read() and spa_ringbuffer_get_read_index() in the previous
        // entry to this function but eventfd_write() happened after them.
        return true;
    }

    FOR_EACH_OUTPUT(i, output) {
        struct scran_output_capture *capture = &output->capture;
        struct ffmpeg_context       *ffmpeg  = &capture->ffmpeg_ctx;
        struct ffmpeg_audio_context *audio   = &ffmpeg->audio;

        if (!(get_output_mask(output) & m_state.locks)
            || !capture_video_is_live(output)
            || ffmpeg->failure_mask & (SCRAN_VIDEO_FAILURE_AUDIO_STREAM | SCRAN_VIDEO_FAILURE_MUX)
        ) {
            continue;
        }

        const int64_t video_start_pts = capture->video_presentation_time_nsec_start;

        // Read all sample chunks
        uint32_t samples_ring_offset           = 0;
        uint32_t samples_ring_offset_chunk_end = 0;
        for (uint32_t chunks_ring_offset = 0; chunks_ring_offset < chunks_filled; ++chunks_ring_offset)
        {
            const struct sample_buffer_chunk *chunk = sample_buffer_borrow_chunk(chunks_ring_offset);
            samples_ring_offset_chunk_end += chunk->n_samples;
            const int64_t chunk_video_pts = chunk->pts - video_start_pts;

            // Handle pts drift. TODO: Handle inter-chunk jitter, with lower tolerance.
            {
                const int64_t frame_samples_end_pts = audio->frame->pts + samples_to_nsec(audio->frame_samples_count);
                const int64_t pts_tolerance         = audio->resync_pts ? 0 : (40 * NSEC_PER_MS);
                const int64_t pts_deviation         = chunk_video_pts - frame_samples_end_pts;

                if (pts_deviation > pts_tolerance) {
                    uint32_t n_silent_samples_needed = nsec_to_samples(pts_deviation);
                    while (n_silent_samples_needed) {
                        const uint32_t n = MIN(n_silent_samples_needed, get_avframe_free_sample_count(audio));
                        av_samples_set_silence(
                            audio->frame->data,
                            audio->frame_samples_count,
                            n,
                            SCRAN_PIPEWIRE_N_CHANNELS,
                            audio->frame->format
                        );
                        audio->frame_samples_count += n;
                        n_silent_samples_needed    -= n;
                        if (!encode_audio_frame_if_ready(output)) {
                            goto output_err_audio_stream;
                        }
                    }
                } else if (pts_deviation < -pts_tolerance) {
                    const uint32_t n_skipped_samples_needed = nsec_to_samples(-pts_deviation);
                    if (n_skipped_samples_needed > chunk->n_samples) {
                        samples_ring_offset += chunk->n_samples;
                        audio->resync_pts = true;
                        continue;
                    }
                    samples_ring_offset += n_skipped_samples_needed;
                }
            }
            audio->resync_pts = false;

            // Write samples from chunk
            while (samples_ring_offset < samples_ring_offset_chunk_end)
            {
                // Write to frame->data
                const uint32_t n_samples_to_write = MIN(samples_ring_offset_chunk_end - samples_ring_offset, get_avframe_free_sample_count(audio));
                sample_buffer_read_samples(audio->frame->data, audio->frame_samples_count, samples_ring_offset, n_samples_to_write);
                samples_ring_offset        += n_samples_to_write;
                audio->frame_samples_count += n_samples_to_write;

                if (!encode_audio_frame_if_ready(output)) {
                    goto output_err_audio_stream;
                }
            }
        }


        goto output_done;

output_err_audio_stream:
        // TODO: Only stop recording audio.
        ffmpeg->failure_mask |= SCRAN_VIDEO_FAILURE_AUDIO_STREAM;
// output_err:
        // write_packet() records MUX failure on its own.
        capture_video_request_stop(output);
output_done:
        // functions called above make their own reference if necessary
        av_packet_unref(audio->packet);
    }

    sample_buffer_pop(chunks_filled);

    return true;
}

bool
scran_pipewire_update(int fd_ready)
{
    if (fd_ready == m_state.loop_fd) {
        return handle_main_loop_fd_ready();
    }
    if (fd_ready == m_state.event_fd) {
        return handle_data_loop_fd_ready();
    }
    return true;
}
