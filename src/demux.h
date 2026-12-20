#ifndef DEMUX_H
#define DEMUX_H

#include <libavformat/avformat.h>
#include "queue.h"

#define DEMUX_MAX_SUBTITLE_STREAMS 8
#define DEMUX_MAX_AUDIO_STREAMS 8

typedef struct {
    AVFormatContext *fmt_ctx;
    int              video_stream_idx;
    int              audio_stream_idx;     /* native index of the SELECTED audio stream */
    int              audio_indices[DEMUX_MAX_AUDIO_STREAMS]; /* native index of every audio stream found */
    int              audio_count;          /* number of embedded audio streams found */
    int              audio_selected;       /* position within audio_indices[] of audio_stream_idx */
    int              subtitle_stream_idx;  /* -1 if none; native index of the SELECTED subtitle stream */
    int              subtitle_indices[DEMUX_MAX_SUBTITLE_STREAMS]; /* native index of every subtitle stream found */
    int              subtitle_count;       /* number of embedded subtitle streams found */
    int              subtitle_selected;    /* position within subtitle_indices[] of subtitle_stream_idx */
    int64_t          duration_us;          /* total file duration in microseconds */
    int              loop_seamless;        /* 1 = loop actual video seamlessly */

    int64_t          video_rebase;      /* rebase-values for seamless looping if audio duration != video-duration */
    int64_t          video_frame_ticks; /* fallback duration for a video packet when the container leaves pkt->duration unset */
    int64_t          audio_rebase;
    int64_t          sub_rebase;

    Queue           *video_queue;
    Queue           *audio_queue;
    Queue           *subtitle_queue;       /* NULL = drop subtitle packets */
} DemuxContext;

int  demux_open(DemuxContext *ctx, const char *filename,
                Queue *video_queue, Queue *audio_queue,
                int64_t hls_max_bandwidth, int separate_audio);
void demux_run(DemuxContext *ctx);
int  demux_seek(DemuxContext *ctx, int64_t target_us);
int  demux_next_chapter(DemuxContext *ctx, int64_t current_us, int64_t *target_us);
int  demux_prev_chapter(DemuxContext *ctx, int64_t current_us, int64_t *target_us);
int  demux_has_subtitles(DemuxContext *ctx);  /* 1 if embedded subtitle stream found */
int  demux_subtitle_count(DemuxContext *ctx); /* number of embedded subtitle streams */
int  demux_select_subtitle(DemuxContext *ctx, int which); /* which = position in track list; 0=ok, -1=out of range */
int  demux_audio_count(DemuxContext *ctx);    /* number of embedded audio streams */
int  demux_select_audio(DemuxContext *ctx, int which); /* which = position in track list; 0=ok, -1=out of range */
void demux_close(DemuxContext *ctx);

#endif
