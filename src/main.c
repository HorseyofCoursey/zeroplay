#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>
#include <fcntl.h>
#include <signal.h>
#include <getopt.h>
#include <libgen.h>
#include <libavformat/avformat.h>
#include "queue.h"
#include "demux.h"
#include "audio.h"
#include "vdec.h"
#include "drm.h"
#include "log.h"
#include "playlist.h"
#include "image.h"
#include "subtitle.h"
#ifdef HAVE_WEBSOCKET
#include "ws.h"
#endif

int g_verbose = 0;

#define KEY_LEFT    1000
#define KEY_RIGHT   1001
#define KEY_UP      1002
#define KEY_DOWN    1003

#define SEEK_SHORT_US   (60LL  * 1000000LL)
#define SEEK_LONG_US    (300LL * 1000000LL)

/* If drm_present() is slower than one frame interval — an SPI/DBI panel
 * flushes the whole framebuffer over a serial bus — the render loop falls
 * permanently behind and the video plays in slow motion. Skip presenting a
 * frame that is already this far past due and move to a fresher one. */
#define VIDEO_LATE_DROP_US  45000

#define MAX_FILES 4

typedef struct {
    const char *paths[MAX_FILES];
    int         path_count;
    int         loop;
    int         loop_seamless;
    int         no_audio;
    int         no_downmix;
    float       vols[MAX_FILES];
    int         vol_count;
    double      start_pos;
    const char *audio_devices[MAX_FILES];
    int         audio_device_count;
    const char *sub_path;
    float       image_duration_s;
    int         shuffle;
    int         recurse;
    int         control;            /* --control: local stdin/stdout control mode */
#ifdef HAVE_WEBSOCKET
    const char *ws_url;
    const char *device_token;
    int         health_port;
#endif
    int64_t     hls_max_bandwidth;
    int         yt_quality;         /* --yt-quality, 0 = default 480p */
} Options;

static void print_usage(void)
{
    fprintf(stderr,
        "usage: zeroplay [options] <path> [path2 ...]\n"
        "\n"
        "  Each path can be a video/image file, a .txt/.m3u playlist,\n"
        "  a directory, a URL, or a YouTube URL.\n"
        "  Up to %d paths may be given; each is assigned\n"
        "  to a connected display in DRM enumeration order.\n"
        "\n"
        "options:\n"
        "  --loop                  loop playlist indefinitely\n"
        "  --loop-seamless         loop one track seamless, indefinitely\n"
        "  --shuffle               randomise playlist order\n"
        "  --recursive             recurse into subdirectories when loading files from a folder\n"
        "  --no-audio              disable audio\n"
        "  --no-downmixing         disable surround to stereo downmix (output as-is)\n"
        "  --vol n                 initial volume 0-200 (default 100). Repeat to\n"
        "                          assign a level per output, in path order; if\n"
        "                          given once it applies to every output.\n"
        "  --pos n                 start position in seconds (video only)\n"
        "  --audio-device dev      ALSA device (default: auto-detect). Repeat to\n"
        "                          assign a device per output, in path order; if\n"
        "                          given once it applies to every output.\n"
        "  --sub path              external subtitle file (.srt)\n"
        "  --hls-bitrate BPS       max HLS bandwidth in bps (or HLS_MAX_BANDWIDTH env)\n"
        "  --yt-quality n          YouTube stream height cap (default: 480)\n"
        "                          e.g. 360, 480, 720, 1080 (requires yt-dlp)\n"
        "  --image-duration n      seconds per image (default 10, 0 = hold forever)\n"
        "  --spi-fill              SPI/DBI panel: crop video to fill (default: fit with bars)\n"
        "  --verbose               print decoder/driver info\n"
        "  --help                  show this message\n"
        "\n"
        "control mode:\n"
        "  --control               read newline commands on stdin, hold the display\n"
        "                          across clips (no console flash between videos).\n"
        "                          commands: load <path> | loadloop <path> | loadp <path> | loadploop <path> | \n"
        "                          next | previous | pause | resume | seek | vol <0-200> | mute | unmute |\n"
        "                          subnext | subprev | subon | suboff | audionext | audioprev | stop |\n"
        "                          quit. <path> may be a single file or a directory/.m3u/.txt playlist;\n"
        "                          next/previous navigate it. subnext/subprev cycle embedded subtitle\n"
        "                          tracks; subon/suboff show/hide them without unloading. audionext/\n"
        "                          audioprev cycle embedded audio tracks (volume/mute carry over).\n"
        "                          run one --control instance per\n"
        "                          output (e.g. one per --audio-device) for independent volume. emits 'ended' on stdout when\n"
        "                          a non-looping clip finishes. an optional initial\n"
        "                          path is auto-looped at startup.\n"
        "\n"
        "websocket mode:\n"
        "  --ws-url URL            backend WebSocket URL (or BACKEND_WS_URL env)\n"
        "  --device-token TOKEN    device auth token (or DEVICE_TOKEN env)\n"
        "  --health-port PORT      health HTTP port (default 3000, or HEALTH_PORT env)\n"
        "\n"
        "controls:\n"
        "  p / space               pause / resume\n"
        "  left / right            seek -/+ 1 minute\n"
        "  up / down               seek -/+ 5 minutes\n"
        "  1-%d                     select output (target for +/-/m below)\n"
        "  + / -                   volume up / down (selected output only)\n"
        "  m                       mute / unmute (selected output only)\n"
        "  i / o                   previous / next chapter\n"
        "  [ / ]                   previous / next embedded subtitle track (selected output)\n"
        "  s                       toggle subtitles on/off (selected output)\n"
        "  j / k                   previous / next embedded audio track (selected output)\n"
        "  n                       skip to next playlist item\n"
        "  b                       go to previous playlist item\n"
        "  q / esc                 quit\n",
        MAX_FILES, MAX_FILES
    );
}

static int parse_args(int argc, char *argv[], Options *opt)
{
    memset(opt, 0, sizeof(*opt));
    opt->image_duration_s = 10.0f;

    static struct option long_opts[] = {
        { "loop",             no_argument,       NULL, 'l' },
        { "loop-seamless",    no_argument,       NULL, 'L' },
        { "shuffle",          no_argument,       NULL, 'r' },
        { "recursive",        no_argument,       NULL, 'R' },
        { "no-audio",         no_argument,       NULL, 'n' },
        { "no-downmixing",    no_argument,       NULL, 'D' },
        { "vol",              required_argument, NULL, 'v' },
        { "pos",              required_argument, NULL, 'p' },
        { "audio-device",     required_argument, NULL, 'a' },
        { "sub",              required_argument, NULL, 's' },
        { "image-duration",   required_argument, NULL, 'd' },
        { "spi-fill",         no_argument,       NULL, 'F' },
        { "verbose",          no_argument,       NULL, 'V' },
        { "control",          no_argument,       NULL, 'C' },
        { "hls-bitrate",      required_argument, NULL, 'B' },
        { "yt-quality",       required_argument, NULL, 'Y' },
        { "help",             no_argument,       NULL, 'h' },
        { "ws-url",           required_argument, NULL, 'W' },
        { "device-token",     required_argument, NULL, 'T' },
        { "health-port",      required_argument, NULL, 'H' },
        { NULL, 0, NULL, 0 }
    };

    int c;
    while ((c = getopt_long(argc, argv, "", long_opts, NULL)) != -1) {
        switch (c) {
            case 'l': opt->loop              = 1;            break;
            case 'L': opt->loop_seamless     = 1;            break;
            case 'r': opt->shuffle           = 1;            break;
            case 'R': opt->recurse           = 1;            break;
            case 'n': opt->no_audio          = 1;            break;
            case 'D': opt->no_downmix        = 1;            break;
            case 'v':
                if (opt->vol_count < MAX_FILES)
                    opt->vols[opt->vol_count++] = atof(optarg);
                else
                    fprintf(stderr,
                            "zeroplay: too many --vol flags, ignoring '%s'\n",
                            optarg);
                break;
            case 'p': opt->start_pos         = atof(optarg); break;
            case 'a':
                if (opt->audio_device_count < MAX_FILES)
                    opt->audio_devices[opt->audio_device_count++] = optarg;
                else
                    fprintf(stderr,
                            "zeroplay: too many --audio-device flags, ignoring '%s'\n",
                            optarg);
                break;
            case 's': opt->sub_path          = optarg;       break;
            case 'd': opt->image_duration_s  = atof(optarg); break;
            case 'F': g_spi_fill             = 1;            break;
            case 'V': g_verbose              = 1;            break;
            case 'C': opt->control           = 1;            break;
            case 'B': opt->hls_max_bandwidth = atoll(optarg); break;
            case 'Y': opt->yt_quality        = atoi(optarg); break;
            case 'h': print_usage(); exit(0);
#ifdef HAVE_WEBSOCKET
            case 'W': opt->ws_url        = optarg;       break;
            case 'T': opt->device_token  = optarg;       break;
            case 'H': opt->health_port   = atoi(optarg); break;
#endif
            default:
                fprintf(stderr, "unknown option — run with --help\n");
                return -1;
        }
    }

    if (opt->hls_max_bandwidth == 0) {
        const char *hb = getenv("HLS_MAX_BANDWIDTH");
        if (!hb) hb = getenv("MPV_HLS_BITRATE");
        if (hb) opt->hls_max_bandwidth = atoll(hb);
    }
    if (opt->yt_quality == 0) {
        const char *yq = getenv("YT_QUALITY");
        if (yq) opt->yt_quality = atoi(yq);
    }
    if (opt->audio_device_count == 0) {
        const char *ad = getenv("AUDIO_DEVICE");
        if (!ad) ad = getenv("MPV_AUDIO_DEVICE");
        if (ad && strcmp(ad, "auto") != 0) opt->audio_devices[opt->audio_device_count++] = ad;
    }
#ifdef HAVE_WEBSOCKET
    if (!opt->ws_url)       opt->ws_url = getenv("BACKEND_WS_URL");
    if (!opt->device_token) opt->device_token = getenv("DEVICE_TOKEN");
    if (opt->health_port == 0) {
        const char *hp = getenv("HEALTH_PORT");
        opt->health_port = hp ? atoi(hp) : 3000;
    }
#endif

#ifdef HAVE_WEBSOCKET
    if (optind >= argc && !opt->ws_url && !opt->control) { print_usage(); return -1; }
#else
    if (optind >= argc && !opt->control) { print_usage(); return -1; }
#endif

    while (optind < argc && opt->path_count < MAX_FILES)
        opt->paths[opt->path_count++] = argv[optind++];

    for (int i = 0; i < opt->vol_count; i++) {
        if (opt->vols[i] < 0)   opt->vols[i] = 0;
        if (opt->vols[i] > 200) opt->vols[i] = 200;
    }
    if (opt->image_duration_s < 0) opt->image_duration_s = 0;

    return 0;
}

/* Parse URL of type: "(video_url)(audio_url)" */
static void parse_separated_video_audio_url(const char *url, char *url_video, char *url_audio)
{
    if (url[0] != '(') {
        strncpy(url_video, url, PLAYLIST_ITEM_PATH_SIZE - 1);
        url_audio[0] = '\0';
        return;
    }

    const char *url_video_open  = url;
    const char *url_video_close = strchr(url, ')');
    if (!url_video_close) return;

    const char *url_audio_open  = url_video_close + 1;
    const char *url_audio_close = strrchr(url, ')');
    if (url_audio_close == url_video_close) return;

    const size_t url_video_size = url_video_close - url_video_open - 1;
    strncpy(url_video, url_video_open + 1, url_video_size);
    url_video[url_video_size] = '\0';

    const size_t url_audio_size = url_audio_close - url_video_close - 2;
    strncpy(url_audio, url_audio_open + 1, url_audio_size);
    url_audio[url_audio_size] = '\0';
}

static struct termios orig_termios;

static void term_restore(void)
{
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
    write(STDOUT_FILENO, "\033[?25h", 6);
}

static void term_raw(void)
{
    tcgetattr(STDIN_FILENO, &orig_termios);
    atexit(term_restore);
    struct termios raw = orig_termios;
    raw.c_lflag &= (unsigned int)~(ECHO | ICANON);
    raw.c_cc[VMIN]  = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    write(STDOUT_FILENO, "\033[?25l", 6);
}

static int key_poll(void)
{
    unsigned char c;
    if (read(STDIN_FILENO, &c, 1) != 1) return 0;
    if (c != 27) return (int)c;
    unsigned char seq[2] = {0, 0};
    if (read(STDIN_FILENO, &seq[0], 1) != 1) return 27;
    if (seq[0] != '[') return 27;
    if (read(STDIN_FILENO, &seq[1], 1) != 1) return 27;
    switch (seq[1]) {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
    }
    return 27;
}

static int64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

static void sleep_us(int64_t us)
{
    if (us <= 0) return;
    struct timespec ts = {
        .tv_sec  = us / 1000000LL,
        .tv_nsec = (us % 1000000LL) * 1000LL
    };
    nanosleep(&ts, NULL);
}

static volatile sig_atomic_t g_signal_quit = 0;
static void signal_handler(int sig) { (void)sig; g_signal_quit = 1; }

#ifdef HAVE_WEBSOCKET
static void crash_handler(int sig)
{
    const char *name = sig == SIGSEGV ? "SIGSEGV" :
                       sig == SIGABRT ? "SIGABRT" :
                       sig == SIGBUS  ? "SIGBUS"  : "UNKNOWN";
    fprintf(stderr, "\n[zeroplay] CRASH: signal %s (%d)\n", name, sig);
    fflush(stderr);
    signal(sig, SIG_DFL);
    raise(sig);
}
#endif

/* ------------------------------------------------------------------ */
/* Subtitle helpers                                                     */
/* ------------------------------------------------------------------ */

static int find_srt_alongside(const char *video_path,
                               char *out, int out_size)
{
    strncpy(out, video_path, (size_t)(out_size - 5));
    out[out_size - 5] = '\0';
    char *dot = strrchr(out, '.');
    if (dot) *dot = '\0';
    strncat(out, ".srt", (size_t)(out_size - (int)strlen(out) - 1));
    return access(out, R_OK) == 0;
}

/* ------------------------------------------------------------------ */
/* PlayerContext                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    Playlist     playlist;
    DemuxContext demux;
    DemuxContext demux_audio;
    VdecContext  vdec;
    AudioContext audio;
    Queue        video_queue;
    Queue        audio_queue;
    Queue        frame_queue;
    pthread_t    dtid, datid, vtid, atid;
    int          pipeline_open;
    int          audio_active;
    int          audio_track;   /* position in demux's audio track list */

    SubtitleContext  sub;
    Queue            sub_queue;
    pthread_t        stid;
    int              sub_active;
    int              sub_embedded;
    int              sub_visible;   /* 0 = decoding but hidden (toggled off) */
    int              sub_track;     /* position in demux's subtitle track list */
    const char      *last_sub_text;

    int          loop;
    int          loop_seamless;

    int64_t      wall_start;
    int          frame_count;
    int          frames_dropped;   /* late frames skipped to stay real-time */
    int64_t      current_pts;
    DecodedFrame *prev_frame;
    DecodedFrame *held_frame;
    int          eos;

    int          image_mode;
    int64_t      image_end_us;

    int          output_idx;
    int          no_audio;
    int          no_downmix;
    int          separate_audio;
    int64_t      image_duration_us;
    int64_t      duration_us;
    DrmContext  *drm_ctx;
} PlayerContext;

typedef struct { PlayerContext *p; } ThreadArg;

static void *demux_thread(void *arg)
{
    PlayerContext *p = ((ThreadArg *)arg)->p; free(arg);
    demux_run(&p->demux); return NULL;
}
static void *demux_audio_thread(void *arg)
{
    PlayerContext *p = ((ThreadArg *)arg)->p; free(arg);
    demux_run(&p->demux_audio); return NULL;
}
static void *vdec_thread(void *arg)
{
    PlayerContext *p = ((ThreadArg *)arg)->p; free(arg);
    vdec_run(&p->vdec); return NULL;
}
static void *audio_thread(void *arg)
{
    PlayerContext *p = ((ThreadArg *)arg)->p; free(arg);
    audio_run(&p->audio); return NULL;
}
static void *subtitle_thread(void *arg)
{
    PlayerContext *p = ((ThreadArg *)arg)->p; free(arg);
    subtitle_run(&p->sub); return NULL;
}

/*
 * Real-time pacing safety valve for slow displays.
 *
 * drm_present() usually returns within a frame interval, but an SPI/DBI
 * panel flushes its whole framebuffer over a serial bus and can take
 * longer than that. The render loop then slips further behind on every
 * frame and playback ends up in slow motion.
 *
 * When the held frame is already well past due, drop it — its decode
 * buffer goes straight back to the decoder, it was never scanned out —
 * and take the next one. Playback stays real-time; the effective frame
 * rate falls to whatever the panel sustains. Never drops the only frame
 * available. Requires wall_start to be set. No-op on a fast display,
 * where frames are never this late.
 */
static DecodedFrame *skip_late_frames(PlayerContext *p)
{
    DecodedFrame *frame = p->held_frame;

    while (now_us() - (p->wall_start + frame->pts_us) > VIDEO_LATE_DROP_US) {
        void *item = NULL;
        if (queue_trypop(&p->frame_queue, &item) != 1)
            break;                        /* nothing fresher to show */
        vdec_requeue_frame(&p->vdec, frame);
        frame = (DecodedFrame *)item;
        p->frame_count++;
        if (++p->frames_dropped % 30 == 0)
            vlog("display: dropped %d late frames — panel can't sustain "
                 "the source frame rate\n", p->frames_dropped);
    }

    p->held_frame = frame;
    return frame;
}

static void player_threads_start(PlayerContext *p)
{
    p->demux.loop_seamless = p->loop_seamless;
    ThreadArg *da = malloc(sizeof(*da)); da->p = p;
    pthread_create(&p->dtid, NULL, demux_thread, da);
    if (p->audio_active && p->separate_audio) {
        ThreadArg *daa = malloc(sizeof(*daa)); daa->p = p;
        pthread_create(&p->datid, NULL, demux_audio_thread, daa);
    }
    ThreadArg *va = malloc(sizeof(*va)); va->p = p;
    pthread_create(&p->vtid, NULL, vdec_thread, va);
    if (p->audio_active) {
        ThreadArg *aa = malloc(sizeof(*aa)); aa->p = p;
        pthread_create(&p->atid, NULL, audio_thread, aa);
    }
    if (p->sub_active && p->sub_embedded) {
        ThreadArg *sa = malloc(sizeof(*sa)); sa->p = p;
        pthread_create(&p->stid, NULL, subtitle_thread, sa);
    }
}

/*
 * Discard everything still sitting in a packet queue, and report how many
 * items went in the bin.
 *
 * queue_close() alone does not stop a consumer: queue_pop() hands back every
 * buffered item before it reports closed, by design, so the tail of a clip
 * still plays out at a natural end of stream. On a switch or a seek that is
 * exactly wrong — the queues hold seconds of already-demuxed media and the
 * consumers grind all of it through the hardware in real time before their
 * join returns.
 *
 * Safe to call with the threads still running: queue_trypop() takes the queue
 * mutex, so we just race the consumer for items and free whatever we win.
 * Also plugs a leak — queue_destroy() never freed what was left behind.
 */
static int queue_drain_packets(Queue *q)
{
    void *item;
    int   n = 0;

    while (queue_trypop(q, &item) == 1) {
        AVPacket *pkt = (AVPacket *)item;
        av_packet_free(&pkt);
        n++;
    }
    return n;
}

/* Same, for the audio queue: it carries AudioPkt wrappers, not bare packets. */
static int queue_drain_audio(Queue *q)
{
    void *item;
    int   n = 0;

    while (queue_trypop(q, &item) == 1) {
        audio_pkt_free((AudioPkt *)item);
        n++;
    }
    return n;
}

/* Same, for decoded frames. These are requeued rather than just freed: the
 * V4L2 CAPTURE buffer behind each one has to go back to the decoder, which
 * outlives this call on the seek path. */
static void queue_drain_frames(PlayerContext *p)
{
    void *item;

    while (queue_trypop(&p->frame_queue, &item) == 1)
        vdec_requeue_frame(&p->vdec, (DecodedFrame *)item);
}

static void player_threads_stop(PlayerContext *p)
{
    queue_close(&p->video_queue);
    queue_close(&p->audio_queue);
    queue_close(&p->frame_queue);
    if (p->sub_active && p->sub_embedded)
        queue_close(&p->sub_queue);

    /* Throw the backlog away so the consumers hit "closed and empty" on their
     * next pop instead of playing it out. */
    int audio_backlog = queue_drain_audio(&p->audio_queue);
    queue_drain_packets(&p->video_queue);
    if (p->sub_active && p->sub_embedded)
        queue_drain_packets(&p->sub_queue);
    queue_drain_frames(p);

    /* Release the audio thread from a pause wait or a blocking write. Only
     * drop the card when there was a backlog: with nothing left to discard
     * this is a natural end of clip and those last samples are the real tail
     * of the audio. */
    if (p->audio_active)
        audio_abort(&p->audio, audio_backlog > 0);

    pthread_join(p->dtid, NULL);
    if (p->audio_active && p->separate_audio)
        pthread_join(p->datid, NULL);
    pthread_join(p->vtid, NULL);
    if (p->audio_active)
        pthread_join(p->atid, NULL);
    if (p->sub_active && p->sub_embedded)
        pthread_join(p->stid, NULL);
}

static void player_queues_reinit(PlayerContext *p)
{
    queue_init(&p->video_queue);
    queue_init(&p->audio_queue);
    queue_init_size(&p->frame_queue, FRAME_QUEUE_SIZE);
    p->demux.video_queue = &p->video_queue;
    p->demux.audio_queue = &p->audio_queue;
    p->vdec.packet_queue = &p->video_queue;
    p->vdec.frame_queue  = &p->frame_queue;
    if (p->audio_active) p->audio.audio_queue = &p->audio_queue;
    if (p->sub_active && p->sub_embedded) {
        queue_init(&p->sub_queue);
        p->demux.subtitle_queue = &p->sub_queue;
        p->sub.subtitle_queue   = &p->sub_queue;
    }
}

static void player_close_pipeline(PlayerContext *p)
{
    if (!p->pipeline_open) return;

    if (p->held_frame) {
        vdec_requeue_frame(&p->vdec, p->held_frame); p->held_frame = NULL;
    }
    if (p->prev_frame) {
        vdec_requeue_frame(&p->vdec, p->prev_frame); p->prev_frame = NULL;
    }

    player_threads_stop(p);
    if (p->audio_active) audio_close(&p->audio);
    if (p->sub_active) {
        subtitle_close(&p->sub);
        if (p->sub_embedded) {
            queue_destroy(&p->sub_queue);
            p->demux.subtitle_queue = NULL;
        }
        p->sub_active    = 0;
        p->sub_embedded  = 0;
        p->last_sub_text = NULL;
        if (p->drm_ctx)
            drm_subtitle_update(p->drm_ctx, p->output_idx, NULL);
    }
    vdec_close(&p->vdec);
    demux_close(&p->demux);
    if (p->audio_active && p->separate_audio)
        demux_close(&p->demux_audio);
    queue_destroy(&p->video_queue);
    queue_destroy(&p->audio_queue);
    queue_destroy(&p->frame_queue);

    p->pipeline_open = 0;
    p->audio_active  = 0;
    p->wall_start    = 0;
    p->frame_count   = 0;
    p->current_pts   = 0;
    p->eos           = 0;
}

/* Which --audio-device applies to a given output: one device given
 * applies to every output (legacy behaviour); otherwise devices map to
 * outputs by position, and an output past the end auto-detects. */
static const char *resolve_audio_device(const Options *opt, int output_idx)
{
    if (opt->audio_device_count == 0) return NULL;
    if (opt->audio_device_count == 1) return opt->audio_devices[0];
    if (output_idx < opt->audio_device_count) return opt->audio_devices[output_idx];
    return NULL;
}

/* Which --vol applies to a given output: one value given applies to every
 * output (legacy behaviour); otherwise values map to outputs by position,
 * and an output past the end falls back to the default 100%. */
static float resolve_vol(const Options *opt, int output_idx)
{
    if (opt->vol_count == 0) return 100.0f;
    if (opt->vol_count == 1) return opt->vols[0];
    if (output_idx < opt->vol_count) return opt->vols[output_idx];
    return 100.0f;
}

static int player_open_video(PlayerContext *p, const char *filename,
                              const char *filename_audio,
                              const Options *opt)
{
    p->separate_audio = filename_audio[0] != '\0';

    queue_init(&p->video_queue);
    queue_init(&p->audio_queue);
    queue_init_size(&p->frame_queue, FRAME_QUEUE_SIZE);

    if (demux_open(&p->demux, filename, &p->video_queue, &p->audio_queue,
                   opt->hls_max_bandwidth, 0) < 0)
        return -1;

    if (!p->no_audio && p->separate_audio)
        if (demux_open(&p->demux_audio, filename_audio, &p->video_queue,
                       &p->audio_queue, opt->hls_max_bandwidth, 1) < 0)
            return -1;

    if (p->no_audio)
        p->demux.audio_stream_idx = -1;

    AVStream *video_stream =
        p->demux.fmt_ctx->streams[p->demux.video_stream_idx];

    if (vdec_open(&p->vdec, video_stream, &p->video_queue, &p->frame_queue) < 0)
        return -1;

    p->audio_active = 0;
    p->audio_track  = p->demux.audio_selected;
    if (!p->no_audio) {
        AVStream *audio_stream = NULL;
        if (p->separate_audio && p->demux_audio.audio_stream_idx >= 0) {
            audio_stream =
                p->demux_audio.fmt_ctx->streams[p->demux_audio.audio_stream_idx];
        } else if (p->demux.audio_stream_idx >= 0) {
            audio_stream =
                p->demux.fmt_ctx->streams[p->demux.audio_stream_idx];
        }

        if (audio_stream && (audio_open(&p->audio, audio_stream,
                                         resolve_audio_device(opt, p->output_idx),
                                         &p->audio_queue,
                                         p->no_downmix) == 0)) {
            p->audio.volume = resolve_vol(opt, p->output_idx) / 100.0f;
            p->audio_active = 1;

            if (p->separate_audio) {
                p->vdec.audio_pts       = &p->audio.audio_pts;
                p->vdec.video_time_base = 1.0 / 1000000LL;
                p->vdec.audio_time_base = av_q2d(
                    p->demux_audio.fmt_ctx->streams[
                        p->demux_audio.audio_stream_idx]->time_base);

                p->audio.video_pts       = &p->current_pts;
                p->audio.video_time_base = 1.0 / 1000000LL;
                p->audio.audio_time_base = av_q2d(
                    p->demux_audio.fmt_ctx->streams[
                        p->demux_audio.audio_stream_idx]->time_base);
            }
        }
    }

    p->duration_us   = p->demux.duration_us;
    p->pipeline_open = 1;

    if (opt->start_pos > 0.0) {
        int64_t start_us = (int64_t)(opt->start_pos * 1000000.0);
        if (start_us > p->duration_us) start_us = p->duration_us;
        demux_seek(&p->demux, start_us);
        if (p->audio_active && p->separate_audio)
            demux_seek(&p->demux_audio, start_us);
        p->current_pts = start_us;
    }

    /* ---- Subtitles ---- */
    p->sub_active    = 0;
    p->sub_embedded  = 0;
    p->sub_visible   = 1;
    p->sub_track     = 0;
    p->last_sub_text = NULL;

    const char *sub_path = opt->sub_path;
    char auto_srt[512] = "";

    if (!sub_path &&
        find_srt_alongside(filename, auto_srt, (int)sizeof(auto_srt))) {
        sub_path = auto_srt;
        fprintf(stderr, "subtitle: auto-detected '%s'\n", sub_path);
    }

    if (sub_path) {
        if (subtitle_open_file(&p->sub, sub_path, 0) == 0)
            p->sub_active = 1;
    } else if (demux_has_subtitles(&p->demux)) {
        AVStream *sub_stream =
            p->demux.fmt_ctx->streams[p->demux.subtitle_stream_idx];
        queue_init(&p->sub_queue);
        p->demux.subtitle_queue = &p->sub_queue;
        if (subtitle_open(&p->sub, sub_stream, &p->sub_queue) == 0) {
            p->sub_active   = 1;
            p->sub_embedded = 1;
        } else {
            queue_destroy(&p->sub_queue);
            p->demux.subtitle_queue = NULL;
        }
    }

    return 0;
}

static void player_seek(PlayerContext *p, int64_t target_us)
{
    if (!p->pipeline_open) return;
    fprintf(stderr, "zeroplay[%d]: seeking to %.1fs...\n",
            p->output_idx, target_us / 1e6);

    if (p->held_frame) { vdec_requeue_frame(&p->vdec, p->held_frame); p->held_frame = NULL; }
    if (p->prev_frame) { vdec_requeue_frame(&p->vdec, p->prev_frame); p->prev_frame  = NULL; }

    player_threads_stop(p);
    demux_seek(&p->demux, target_us);
    if (p->audio_active && p->separate_audio)
        demux_seek(&p->demux_audio, target_us);
    vdec_flush(&p->vdec);
    if (p->audio_active) audio_flush(&p->audio);
    if (p->sub_active)   subtitle_flush(&p->sub);
    player_queues_reinit(p);

    p->wall_start    = 0;
    p->frame_count   = 0;
    p->eos           = 0;
    p->last_sub_text = NULL;

    player_threads_start(p);
}

/*
 * Switch to another embedded subtitle track (delta = +1/-1, wrapping).
 * Returns -1 if there is no other track (external .srt, or only one/zero
 * embedded streams) and does nothing in that case.
 *
 * Reopening the subtitle decoder for a different native stream mid-playback
 * races the demux thread, which keeps pushing packets for whichever stream
 * subtitle_stream_idx currently names. The only safe way to repoint it is
 * the same stop-everything/reseek/restart sequence player_seek() already
 * uses for ordinary seeks, so this switch costs a seek-sized hiccup and
 * resumes at the same position.
 */
static int player_switch_subtitle_track(PlayerContext *p, int delta)
{
    if (!p->pipeline_open || !p->sub_embedded) return -1;

    int count = demux_subtitle_count(&p->demux);
    if (count < 2) return -1;

    int next = ((p->sub_track + delta) % count + count) % count;
    if (next == p->sub_track) return -1;

    int64_t resume_us = p->current_pts;

    if (p->held_frame) { vdec_requeue_frame(&p->vdec, p->held_frame); p->held_frame = NULL; }
    if (p->prev_frame) { vdec_requeue_frame(&p->vdec, p->prev_frame); p->prev_frame  = NULL; }

    player_threads_stop(p);

    subtitle_close(&p->sub);
    demux_select_subtitle(&p->demux, next);
    p->sub_track = next;

    AVStream *sub_stream =
        p->demux.fmt_ctx->streams[p->demux.subtitle_stream_idx];
    if (subtitle_open(&p->sub, sub_stream, &p->sub_queue) != 0) {
        fprintf(stderr, "subtitle: failed to open track %d\n", next);
        p->sub_active   = 0;
        p->sub_embedded = 0;
        p->demux.subtitle_queue = NULL;
    }

    demux_seek(&p->demux, resume_us);
    if (p->audio_active && p->separate_audio)
        demux_seek(&p->demux_audio, resume_us);
    vdec_flush(&p->vdec);
    if (p->audio_active) audio_flush(&p->audio);
    player_queues_reinit(p);

    p->wall_start    = 0;
    p->frame_count   = 0;
    p->eos           = 0;
    p->last_sub_text = NULL;

    player_threads_start(p);

    fprintf(stderr, "zeroplay[%d]: subtitle track %d/%d\n",
            p->output_idx, p->sub_track + 1, count);
    return 0;
}

/*
 * Switch to another embedded audio track in the current file (delta =
 * +1/-1, wrapping). Only applies when audio comes from the main file —
 * not --no-audio, and not the separate-audio-file case (--audio paired
 * with a second path), where there's only ever one audio stream to pick
 * from anyway.
 *
 * Same stop-everything/reseek/restart cost as player_switch_subtitle_track
 * and for the same reason: the demux thread can't be safely repointed at a
 * different native stream while it's running. Volume and mute are saved
 * and restored across the switch since audio_open() resets both to
 * defaults.
 */
static int player_switch_audio_track(PlayerContext *p, int delta, const Options *opt)
{
    if (!p->pipeline_open || p->no_audio || p->separate_audio) return -1;

    int count = demux_audio_count(&p->demux);
    if (count < 2) return -1;

    int next = ((p->audio_track + delta) % count + count) % count;
    if (next == p->audio_track) return -1;

    int64_t resume_us    = p->current_pts;
    float   saved_volume = p->audio_active ? p->audio.volume : 1.0f;
    int     saved_muted  = p->audio_active ? p->audio.muted  : 0;

    if (p->held_frame) { vdec_requeue_frame(&p->vdec, p->held_frame); p->held_frame = NULL; }
    if (p->prev_frame) { vdec_requeue_frame(&p->vdec, p->prev_frame); p->prev_frame  = NULL; }

    player_threads_stop(p);

    if (p->audio_active) audio_close(&p->audio);

    demux_select_audio(&p->demux, next);
    p->audio_track = next;

    AVStream *audio_stream =
        p->demux.fmt_ctx->streams[p->demux.audio_stream_idx];
    p->audio_active = (audio_open(&p->audio, audio_stream,
                                   resolve_audio_device(opt, p->output_idx),
                                   &p->audio_queue, p->no_downmix) == 0);
    if (p->audio_active) {
        p->audio.volume = saved_volume;
        p->audio.muted  = saved_muted;
    } else {
        fprintf(stderr, "audio: failed to open track %d\n", next);
        /* Nobody will drain audio_queue — stop the demux thread from ever
         * routing packets into it, or it blocks there forever. */
        p->demux.audio_stream_idx = -1;
    }

    demux_seek(&p->demux, resume_us);
    vdec_flush(&p->vdec);
    if (p->audio_active) audio_flush(&p->audio);
    if (p->sub_active)   subtitle_flush(&p->sub);
    player_queues_reinit(p);

    p->wall_start    = 0;
    p->frame_count   = 0;
    p->eos           = 0;
    p->last_sub_text = NULL;

    player_threads_start(p);

    fprintf(stderr, "zeroplay[%d]: audio track %d/%d\n",
            p->output_idx, p->audio_track + 1, count);
    return 0;
}

static int show_image(PlayerContext *p, const char *path, DrmContext *drm, int64_t image_duration_us )
{
    uint8_t *pixels = NULL;
    int w = 0, h = 0, stride = 0;
    if (image_decode_xrgb(path, &pixels, &w, &h, &stride) == 0) {

        p->image_mode   = 1;
        p->image_end_us = (image_duration_us > 0) ? now_us() + image_duration_us : 0;

        drm_present_image(drm, p->output_idx, pixels, w, h, stride);
        free(pixels);
        return 0;
    }

    return -1;
}

static int player_advance_to_next(PlayerContext *p, DrmContext *drm,
                                   const Options *opt)
{
    if (playlist_advance(&p->playlist) < 0)
        return -1;

    PlaylistItem *item = playlist_current(&p->playlist);
    if (!item) return -1;

    if (item->type == ITEM_IMAGE) {
        player_close_pipeline(p);
        p->image_mode = 0;

        int64_t dur = (item->duration_us >= 0) ? item->duration_us
                                                : p->image_duration_us;
        if (show_image(p, item->path, drm, dur) == 0) {
            fprintf(stderr, "zeroplay[%d]: showing '%s'\n",
                    p->output_idx, basename(item->path));
        } else {
            fprintf(stderr, "zeroplay[%d]: failed to decode image '%s', skipping\n",
                    p->output_idx, item->path);
            return player_advance_to_next(p, drm, opt);
        }

    } else {
        player_close_pipeline(p);
        p->image_mode = 0;

        if (player_open_video(p, item->path, item->path_audio, opt) < 0) {
            fprintf(stderr, "zeroplay[%d]: failed to open '%s', skipping\n",
                    p->output_idx, item->path);
            return player_advance_to_next(p, drm, opt);
        }
        fprintf(stderr, "zeroplay[%d]: playing '%s'\n",
                p->output_idx, basename(item->path));
        player_threads_start(p);
    }

    return 0;
}

static int player_open(PlayerContext *p, const char *path,
                        const char *path_audio,
                        const Options *opt, int output_idx, DrmContext *drm)
{
    memset(p, 0, sizeof(*p));
    p->output_idx        = output_idx;
    p->no_audio          = opt->no_audio;
    p->no_downmix        = opt->no_downmix;
    p->separate_audio    = 0;
    p->image_duration_us = (int64_t)(opt->image_duration_s * 1000000.0);
    p->drm_ctx           = drm;
    p->loop_seamless     = opt->loop_seamless;

    if (playlist_open(&p->playlist, path, path_audio,
                      opt->loop, opt->shuffle, opt->recurse, opt->yt_quality) < 0)
        return -1;

    PlaylistItem *item = playlist_current(&p->playlist);
    if (!item) { playlist_close(&p->playlist); return -1; }

    if (item->type == ITEM_IMAGE) {
        int64_t dur = (item->duration_us >= 0) ? item->duration_us
                                                : p->image_duration_us;
        if (show_image(p, item->path, drm, dur) < 0){
            if (player_advance_to_next(p, drm, opt) < 0) {
                playlist_close(&p->playlist);
                return -1;
            }
            return 0;
        }
        fprintf(stderr, "zeroplay[%d]: image '%s' (%.0fs)\n",
                output_idx, item->path, (double)dur / 1e6);
    } else {
        if (player_open_video(p, item->path, item->path_audio, opt) < 0) {
            playlist_close(&p->playlist);
            return -1;
        }
        fprintf(stderr, "zeroplay[%d]: playing '%s'\n",
                output_idx, basename(item->path));
    }

    return 0;
}

static void player_shutdown(PlayerContext *p)
{
    player_close_pipeline(p);
    playlist_close(&p->playlist);
}

static void player_go_to_prev(PlayerContext *p, DrmContext *drm,
                               const Options *opt)
{
    player_close_pipeline(p);
    p->image_mode = 0;

    if (playlist_prev(&p->playlist) < 0) return;

    PlaylistItem *item = playlist_current(&p->playlist);
    if (!item) return;

    if (item->type == ITEM_IMAGE) {
        int64_t dur = (item->duration_us >= 0) ? item->duration_us
                                                : p->image_duration_us;
        if (show_image(p, item->path, drm, dur) == 0) {
            fprintf(stderr, "zeroplay[%d]: showing '%s'\n",
                    p->output_idx, basename(item->path));
        } else {
            fprintf(stderr, "zeroplay[%d]: failed to decode image '%s'\n",
                    p->output_idx, item->path);
        }
    } else {
        if (player_open_video(p, item->path, item->path_audio, opt) == 0)
            player_threads_start(p);
    }
}

/* ------------------------------------------------------------------ */
/* WebSocket mode                                                       */
/* ------------------------------------------------------------------ */

#ifdef HAVE_WEBSOCKET
static int run_ws_mode(Options *opt)
{
    DrmContext drm;
    if (drm_open(&drm) < 0)
        return 1;

    WsCmdQueue    cmd_queue;
    WsSharedState shared;
    ws_cmd_queue_init(&cmd_queue);
    ws_shared_state_init(&shared);
    ws_shared_state_set_player_ready(&shared, 1);

    WsConfig ws_cfg = {
        .backend_ws_url    = opt->ws_url,
        .device_token      = opt->device_token,
        .health_port       = opt->health_port,
        .state_interval_ms = 5000,
        .ping_interval_ms  = 20000,
    };

    WsContext *ws = ws_create(&ws_cfg, &cmd_queue, &shared);
    if (!ws) {
        fprintf(stderr, "zeroplay: failed to create ws context\n");
        drm_close(&drm);
        return 1;
    }
    if (ws_start(ws) < 0) {
        ws_destroy(ws);
        drm_close(&drm);
        return 1;
    }

    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGSEGV, crash_handler);
    signal(SIGABRT, crash_handler);
    signal(SIGBUS,  crash_handler);

    {
        struct sched_param sp = { .sched_priority = 10 };
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    }

    PlayerContext player;
    memset(&player, 0, sizeof(player));
    player.output_idx = 0;
    player.no_audio   = opt->no_audio;
    player.no_downmix = opt->no_downmix;
    player.loop_seamless   = opt->loop_seamless;

    int paused = 0;
    int audio_started = 0;

    fprintf(stderr, "zeroplay: ws mode — idle, waiting for commands\n");

    while (!g_signal_quit) {
        WsCommand cmd;
        while (ws_cmd_queue_pop(&cmd_queue, &cmd)) {
            switch (cmd.type) {
            case CMD_LOAD: {
                fprintf(stderr, "zeroplay: load %s\n", cmd.url);
                player_close_pipeline(&player);
                paused = 0;
                audio_started = 0;

                /* cmd.url is opened as a playlist (single file, directory,
                 * or .m3u/.txt) so next/previous can navigate it afterwards. */
                char path[PLAYLIST_ITEM_PATH_SIZE];
                char path_audio[PLAYLIST_ITEM_PATH_SIZE] = "";
                parse_separated_video_audio_url(cmd.url, path, path_audio);

                playlist_close(&player.playlist);
                PlaylistItem *item = NULL;
                if (playlist_open(&player.playlist, path, path_audio, opt->loop,
                                   opt->shuffle, opt->recurse, opt->yt_quality) == 0)
                    item = playlist_current(&player.playlist);

                if (!item || player_open_video(&player, item->path, item->path_audio, opt) < 0) {
                    fprintf(stderr, "zeroplay: failed to open %s\n", cmd.url);
                    ws_shared_state_set_idle(&shared, 1);
                    ws_shared_state_set_url(&shared, NULL);
                    ws_shared_state_set_position(&shared, -1.0);
                } else {
                    if (player.audio_active)
                        audio_pause(&player.audio);
                    player_threads_start(&player);
                    ws_shared_state_set_idle(&shared, 0);
                    ws_shared_state_set_url(&shared, item->path);
                    ws_shared_state_set_paused(&shared, 0);
                }
                break;
            }
            case CMD_NEXT:
            case CMD_PREV: {
                int is_next = (cmd.type == CMD_NEXT);
                int ok = is_next ? (playlist_advance(&player.playlist) == 0)
                                   : (playlist_prev(&player.playlist) == 0);
                if (!ok) {
                    fprintf(stderr, "zeroplay: no %s item in playlist\n",
                            is_next ? "next" : "previous");
                    break;
                }

                PlaylistItem *item = playlist_current(&player.playlist);
                if (!item) break;

                player_close_pipeline(&player);
                paused = 0;
                audio_started = 0;

                if (player_open_video(&player, item->path, item->path_audio, opt) < 0) {
                    fprintf(stderr, "zeroplay: failed to open %s\n", item->path);
                    ws_shared_state_set_idle(&shared, 1);
                    ws_shared_state_set_url(&shared, NULL);
                    ws_shared_state_set_position(&shared, -1.0);
                } else {
                    if (player.audio_active)
                        audio_pause(&player.audio);
                    player_threads_start(&player);
                    ws_shared_state_set_idle(&shared, 0);
                    ws_shared_state_set_url(&shared, item->path);
                    ws_shared_state_set_paused(&shared, 0);
                }
                break;
            }
            case CMD_PLAY:
                if (player.pipeline_open && paused) {
                    paused = 0;
                    if (player.held_frame)
                        player.wall_start = now_us() - player.held_frame->pts_us;
                    if (player.audio_active && audio_started)
                        audio_resume(&player.audio);
                    ws_shared_state_set_paused(&shared, 0);
                    fprintf(stderr, "zeroplay: play\n");
                }
                break;
            case CMD_PAUSE:
                if (player.pipeline_open && !paused) {
                    paused = 1;
                    if (player.audio_active)
                        audio_pause(&player.audio);
                    ws_shared_state_set_paused(&shared, 1);
                    fprintf(stderr, "zeroplay: pause\n");
                }
                break;
            case CMD_STOP:
                fprintf(stderr, "zeroplay: stop\n");
                player_close_pipeline(&player);
                paused = 0;
                ws_shared_state_set_idle(&shared, 1);
                ws_shared_state_set_url(&shared, NULL);
                ws_shared_state_set_position(&shared, -1.0);
                ws_shared_state_set_paused(&shared, 0);
                break;
            case CMD_SEEK:
                if (player.pipeline_open) {
                    int64_t target_us = cmd.seek_position_ms * 1000LL;
                    if (target_us < 0) target_us = 0;
                    if (player.duration_us > 0 && target_us > player.duration_us)
                        target_us = player.duration_us;
                    int was_paused = paused;
                    paused = 0;
                    player_seek(&player, target_us);
                    player.current_pts = target_us;
                    ws_shared_state_set_position(&shared, target_us / 1e6);
                    if (was_paused) {
                        paused = 1;
                        if (player.audio_active)
                            audio_pause(&player.audio);
                    }
                    fprintf(stderr, "zeroplay: seek to %.1fs\n", target_us / 1e6);
                }
                break;
            case CMD_SUB_NEXT:
            case CMD_SUB_PREV: {
                int delta = (cmd.type == CMD_SUB_NEXT) ? 1 : -1;
                if (player_switch_subtitle_track(&player, delta) < 0)
                    fprintf(stderr, "zeroplay: no other subtitle track\n");
                break;
            }
            case CMD_SUB_ON:
            case CMD_SUB_OFF: {
                int want_on = (cmd.type == CMD_SUB_ON);
                if (player.sub_active) {
                    player.sub_visible = want_on;
                    if (!want_on)
                        drm_subtitle_update(&drm, player.output_idx, NULL);
                    player.last_sub_text = NULL;
                }
                fprintf(stderr, "zeroplay: subtitles %s\n", want_on ? "on" : "off");
                break;
            }
            case CMD_AUDIO_NEXT:
            case CMD_AUDIO_PREV: {
                int delta = (cmd.type == CMD_AUDIO_NEXT) ? 1 : -1;
                if (player_switch_audio_track(&player, delta, opt) < 0)
                    fprintf(stderr, "zeroplay: no other audio track\n");
                break;
            }
            default:
                break;
            }
        }

        if (!player.pipeline_open) { sleep_us(50000); continue; }
        if (paused)                 { sleep_us(10000); continue; }

        PlayerContext *p = &player;

        if (!p->held_frame) {
            void *item = NULL;
            int rc = queue_trypop(&p->frame_queue, &item);
            if (rc == 0) { sleep_us(2000); continue; }
            if (rc < 0) {
		if (p->prev_frame) {
        	    vdec_requeue_frame(&p->vdec, p->prev_frame);
                    p->prev_frame = NULL;
    		}
                fprintf(stderr, "zeroplay: end of stream\n");
                player_close_pipeline(p);
                ws_shared_state_set_idle(&shared, 1);
                ws_shared_state_set_position(&shared, -1.0);
                ws_shared_state_set_paused(&shared, 0);
                continue;
            }
            p->held_frame = (DecodedFrame *)item;
            p->frame_count++;
        }

        DecodedFrame *frame = p->held_frame;

        if (p->frame_count == 1 || p->wall_start == 0)
            p->wall_start = now_us() - frame->pts_us;

        frame = skip_late_frames(p);

        p->current_pts = frame->pts_us;
        ws_shared_state_set_position(&shared, frame->pts_us / 1e6);

        if (p->sub_active && p->sub_visible) {
            const char *sub = subtitle_get_active(&p->sub, p->current_pts);
            if (sub != p->last_sub_text) {
                drm_subtitle_update(&drm, p->output_idx, sub);
                p->last_sub_text = sub;
            }
        }

        int64_t due = p->wall_start + frame->pts_us;
        int64_t now = now_us();

        if (due <= now) {
            drm_present(&drm, 0, frame);
            if (!audio_started && p->audio_active && !paused) {
                audio_resume(&p->audio);
                audio_started = 1;
                fprintf(stderr, "zeroplay: audio started (after first frame)\n");
            }
            p->held_frame = NULL;
            if (p->prev_frame)
                vdec_requeue_frame(&p->vdec, p->prev_frame);
            p->prev_frame = frame;
        } else {
            int64_t sl = due - now;
            if (sl > 2000) sl = 2000;
            if (sl > 0) sleep_us(sl);
        }
    }

    fprintf(stderr, "zeroplay: shutting down\n");
    player_close_pipeline(&player);
    ws_destroy(ws);
    ws_cmd_queue_destroy(&cmd_queue);
    ws_shared_state_destroy(&shared);
    drm_close(&drm);
    return 0;
}
#endif /* HAVE_WEBSOCKET */

/* ------------------------------------------------------------------ */
/* Local control mode                                                   */
/*                                                                      */
/* A single long-lived process that opens DRM once and switches the     */
/* playing clip on command, holding the display the whole time. Because  */
/* DRM is never released, the framebuffer console never reappears        */
/* between clips and the last frame of the outgoing clip stays on screen */
/* until the first frame of the incoming clip is presented — no flash.   */
/*                                                                      */
/* Commands (newline-terminated, on stdin):                             */
/*   load <path>      play <path> once; emit "ended" on stdout at EOS    */
/*   loadloop <path>  play <path>, re-opening it seamlessly at each EOS  */
/*   loadp <path>      play <path> once; emit "ended" on stdout at EOS - start paused   */
/*   loadploop <path>  play <path>, re-opening it seamlessly at each EOS - start paused  */
/*   pause / resume   pause / resume playback                           */
/*   stop             close the pipeline (holds last frame)             */
/*   quit             exit cleanly (restores the console)               */
/* Events (on stdout): "ready" at startup, "ended" when a non-looping    */
/* clip finishes.                                                       */
/* ------------------------------------------------------------------ */

/* Non-blocking line reader over stdin. Returns 1 and fills `line`
 * (NUL-terminated, trailing CR/LF stripped) when a full command is ready,
 * 0 when nothing is available yet, and -1 when stdin has hit EOF (the
 * controller closed the pipe). Single-threaded use only. */
static int control_read_line(char *line, size_t cap)
{
    static char   buf[PLAYLIST_ITEM_PATH_SIZE * 2];
    static size_t len = 0;

    for (;;) {
        char *nl = memchr(buf, '\n', len);
        if (nl) {
            size_t n    = (size_t)(nl - buf);
            size_t copy = n < cap - 1 ? n : cap - 1;
            memcpy(line, buf, copy);
            line[copy] = '\0';
            if (copy > 0 && line[copy - 1] == '\r') line[copy - 1] = '\0';
            size_t rest = len - (n + 1);
            memmove(buf, nl + 1, rest);
            len = rest;
            return 1;
        }
        if (len >= sizeof(buf) - 1) len = 0;  /* overlong line — discard */

        ssize_t r = read(STDIN_FILENO, buf + len, sizeof(buf) - 1 - len);
        if (r > 0)  { len += (size_t)r; continue; }  /* re-check for newline */
        if (r == 0) return -1;                        /* EOF */
        return 0;                                      /* EAGAIN — none ready */
    }
}

static int run_control_mode(Options *opt)
{
    DrmContext drm;
    if (drm_open(&drm) < 0)
        return 1;

    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);

    /* Poll stdin without stalling the render loop. */
    int fl = fcntl(STDIN_FILENO, F_GETFL, 0);
    if (fl != -1) fcntl(STDIN_FILENO, F_SETFL, fl | O_NONBLOCK);

    {
        struct sched_param sp = { .sched_priority = 10 };
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    }

    PlayerContext player;
    memset(&player, 0, sizeof(player));
    player.output_idx        = 0;
    player.no_audio          = opt->no_audio;
    player.no_downmix        = opt->no_downmix;
    player.drm_ctx           = &drm;
    player.image_duration_us = (int64_t)(opt->image_duration_s * 1000000.0);
    player.loop_seamless     = opt->loop_seamless;

    /* ExternalPlayer Menu OSD: drawn by the existing DRM subtitle overlay. */
    char osd_text[1024] = "";
    int64_t osd_deadline_us = 0;  /* 0 means persistent */
    int osd_visible = 0;
    int  paused        = 0;
    int  audio_started = 0;
    int  current_loop  = 0;
    int  play_image = 0;
    char current_path[PLAYLIST_ITEM_PATH_SIZE]  = "";
    char current_audio[PLAYLIST_ITEM_PATH_SIZE] = "";

    fprintf(stderr, "zeroplay: control mode — ready\n");
    printf("ready\n");
    fflush(stdout);

    /* Optional initial path is auto-looped so the screen is live immediately.
     * It's opened as a playlist (single file, directory, or .m3u/.txt) so
     * next/previous can navigate it right away, same as a "load" command. */
    if (opt->path_count > 0) {
        char path[PLAYLIST_ITEM_PATH_SIZE];
        char path_audio[PLAYLIST_ITEM_PATH_SIZE] = "";
        parse_separated_video_audio_url(opt->paths[0], path, path_audio);

        PlaylistItem *item = NULL;
        if (playlist_open(&player.playlist, path, path_audio, opt->loop,
                           opt->shuffle, opt->recurse, opt->yt_quality) == 0)
            item = playlist_current(&player.playlist);

        if (!item) {
            fprintf(stderr, "zeroplay: failed to open initial path '%s'\n", opt->paths[0]);
        } else if (item->type == ITEM_IMAGE) {
            if (show_image(&player, item->path, &drm, 0) < 0) {
                fprintf(stderr, "zeroplay: failed to open initial image '%s'\n", item->path);
            } else {
                play_image   = 1;
                current_loop = 1;
            }
        } else {
            snprintf(current_path,  sizeof(current_path),  "%s", item->path);
            snprintf(current_audio, sizeof(current_audio), "%s", item->path_audio);
            if (player_open_video(&player, current_path, current_audio, opt) == 0) {
                if (player.audio_active) audio_pause(&player.audio);
                player_threads_start(&player);
                current_loop  = 1;
                audio_started = 0;
            } else {
                fprintf(stderr, "zeroplay: failed to open initial video '%s'\n", current_path);
                current_path[0] = '\0';
            }
        }
    }

    while (!g_signal_quit) {
        char line[PLAYLIST_ITEM_PATH_SIZE + 32];
        int  lr;
        while ((lr = control_read_line(line, sizeof(line))) == 1) {
            char *cmd = line;
            while (*cmd == ' ') cmd++;
            char *arg = strchr(cmd, ' ');
            if (arg) { *arg++ = '\0'; while (*arg == ' ') arg++; }

            if ((strcmp(cmd, "load") == 0 || strcmp(cmd, "loadloop") == 0
                 || strcmp(cmd, "loadp") == 0 || strcmp(cmd, "loadploop") == 0)
                    && arg && *arg) {
                int loop          = (strcmp(cmd, "loadloop") == 0 || strcmp(cmd, "loadploop") == 0);
                int start_paused  = (cmd[4] == 'p');

                player_close_pipeline(&player);
                paused        = start_paused;
                audio_started = 0;

                /* arg is opened as a playlist (single file, directory, or
                 * .m3u/.txt) so next/previous can navigate it afterwards. */
                char path[PLAYLIST_ITEM_PATH_SIZE];
                char path_audio[PLAYLIST_ITEM_PATH_SIZE] = "";
                parse_separated_video_audio_url(arg, path, path_audio);

                playlist_close(&player.playlist);
                PlaylistItem *item = NULL;
                if (playlist_open(&player.playlist, path, path_audio, opt->loop,
                                   opt->shuffle, opt->recurse, opt->yt_quality) == 0)
                    item = playlist_current(&player.playlist);

                if (!item) {
                    fprintf(stderr, "zeroplay: failed to open '%s'\n", arg);
                    current_path[0] = '\0';
                    current_loop    = 0;
                } else if (item->type == ITEM_IMAGE) {
                    int64_t image_duration_us = loop ? 0: player.image_duration_us;

                    current_loop = loop;
                    if (show_image(&player, item->path, &drm, image_duration_us) == 0) {
                        fprintf(stderr, "zeroplay[%d]: showing '%s'\n",
                                player.output_idx, basename(item->path));

                        play_image = 1;
                    }
                } else{
                    /* Seamless looping is per clip here, not per session: the
                     * demuxer never reports EOF in seamless mode, so applying it
                     * to a one-shot "load" would swallow the "ended" event and
                     * leave the controller waiting forever. */
                    player.loop_seamless = loop && opt->loop_seamless;

                    play_image = 0;
                    snprintf(current_path,  sizeof(current_path),  "%s", item->path);
                    snprintf(current_audio, sizeof(current_audio), "%s", item->path_audio);
                    if (player_open_video(&player, current_path, current_audio, opt) < 0) {
                        fprintf(stderr, "zeroplay: failed to open '%s'\n", current_path);
                        current_path[0] = '\0';
                        current_loop    = 0;
                    } else {
                        if (player.audio_active) audio_pause(&player.audio);

                        player_threads_start(&player);
                        current_loop = loop;
                        fprintf(stderr, "zeroplay: %s%s %s\n",
                                loop ? "loadloop" : "load",
                                start_paused ? " paused" : "", current_path);
                    }
                }
            } else if (strcmp(cmd, "next") == 0 || strcmp(cmd, "previous") == 0) {
                int is_next = (strcmp(cmd, "next") == 0);
                int ok = is_next ? (playlist_advance(&player.playlist) == 0)
                                  : (playlist_prev(&player.playlist) == 0);
                if (!ok) {
                    fprintf(stderr, "zeroplay: no %s item in playlist\n",
                            is_next ? "next" : "previous");
                    continue;
                }

                PlaylistItem *item = playlist_current(&player.playlist);
                if (!item) continue;

                player_close_pipeline(&player);
                audio_started = 0;

                if (item->type == ITEM_IMAGE) {
                    int64_t image_duration_us = current_loop ? 0 : player.image_duration_us;
                    if (show_image(&player, item->path, &drm, image_duration_us) == 0) {
                        fprintf(stderr, "zeroplay[%d]: showing '%s'\n",
                                player.output_idx, basename(item->path));
                        play_image = 1;
                    } else {
                        fprintf(stderr, "zeroplay: failed to decode image '%s'\n", item->path);
                    }
                } else {
                    play_image = 0;
                    snprintf(current_path,  sizeof(current_path),  "%s", item->path);
                    snprintf(current_audio, sizeof(current_audio), "%s", item->path_audio);
                    if (player_open_video(&player, current_path, current_audio, opt) == 0) {
                        if (player.audio_active) audio_pause(&player.audio);
                        player_threads_start(&player);
                        fprintf(stderr, "zeroplay[%d]: playing '%s'\n",
                                player.output_idx, basename(current_path));
                    } else {
                        fprintf(stderr, "zeroplay: failed to open '%s'\n", current_path);
                        current_path[0] = '\0';
                        current_loop    = 0;
                    }
                }
            } else if (strcmp(cmd, "osd") == 0 && arg && *arg) {
                /* osd <duration_ms> <text>; duration 0 = persistent.
                 * Use literal \n sequences for multi-line menus. */
                char *endptr = NULL;
                long ms = strtol(arg, &endptr, 10);
                if (endptr == arg || !endptr || *endptr != ' ' || ms < 0 || ms > 3600000) {
                    fprintf(stderr, "zeroplay: usage osd <0..3600000> <text>\n");
                } else {
                    const char *src = endptr + 1;
                    size_t j = 0;
                    while (*src && j < sizeof(osd_text) - 1) {
                        if (src[0] == '\\' && src[1] == 'n') {
                            osd_text[j++] = '\n'; src += 2;
                        } else {
                            osd_text[j++] = *src++;
                        }
                    }
                    osd_text[j] = 0;
                    drm_subtitle_update(&drm, player.output_idx, osd_text);
                    osd_visible = 1;
                    osd_deadline_us = ms ? now_us() + (int64_t)ms * 1000 : 0;
                    printf("osd_ok\n"); fflush(stdout);
                }
            } else if (strcmp(cmd, "osdclear") == 0) {
                osd_visible = 0;
                osd_text[0] = 0;
                drm_subtitle_update(&drm, player.output_idx, NULL);
				player.last_sub_text = NULL;
                printf("osd_ok\n"); fflush(stdout);
            } else if (strcmp(cmd, "pause") == 0) {
                if (player.pipeline_open && !paused) {
                    paused = 1;
                    if (player.audio_active) audio_pause(&player.audio);
                }
            } else if (strcmp(cmd, "resume") == 0) {
                if (player.pipeline_open && paused) {
                    paused = 0;
                    if (player.held_frame)
                        player.wall_start = now_us() - player.held_frame->pts_us;
                    if (player.audio_active && audio_started)
                        audio_resume(&player.audio);
                }
            } else if (strcmp(cmd, "vol") == 0) {
                if (!arg || !*arg) {
                    fprintf(stderr, "zeroplay: vol requires a level 0-200\n");
                    continue;
                }
                float level = atof(arg);
                if (level < 0)   level = 0;
                if (level > 200) level = 200;
                if (player.audio_active) player.audio.volume = level / 100.0f;
                fprintf(stderr, "zeroplay[%d]: volume %.0f%%\n",
                        player.output_idx, level);
            } else if (strcmp(cmd, "mute") == 0) {
                if (player.audio_active) player.audio.muted = 1;
                fprintf(stderr, "zeroplay[%d]: muted\n", player.output_idx);
            } else if (strcmp(cmd, "unmute") == 0) {
                if (player.audio_active) player.audio.muted = 0;
                fprintf(stderr, "zeroplay[%d]: unmuted\n", player.output_idx);
            } else if (strcmp(cmd, "subnext") == 0 || strcmp(cmd, "subprev") == 0) {
                int delta = (strcmp(cmd, "subnext") == 0) ? 1 : -1;
                if (player_switch_subtitle_track(&player, delta) < 0)
                    fprintf(stderr, "zeroplay: no other subtitle track\n");
            } else if (strcmp(cmd, "audionext") == 0 || strcmp(cmd, "audioprev") == 0) {
                int delta = (strcmp(cmd, "audionext") == 0) ? 1 : -1;
                if (player_switch_audio_track(&player, delta, opt) < 0)
                    fprintf(stderr, "zeroplay: no other audio track\n");
            } else if (strcmp(cmd, "subon") == 0 || strcmp(cmd, "suboff") == 0) {
                int want_on = (strcmp(cmd, "subon") == 0);
                if (player.sub_active) {
                    player.sub_visible = want_on;
                    if (!want_on && !osd_visible)
                        drm_subtitle_update(&drm, player.output_idx, NULL);
                    player.last_sub_text = NULL;
                }
                fprintf(stderr, "zeroplay[%d]: subtitles %s\n",
                        player.output_idx, want_on ? "on" : "off");
            } else if (strcmp(cmd, "stop") == 0) {
                player_close_pipeline(&player);
                current_loop    = 0;
                current_path[0] = '\0';
                paused          = 0;
                play_image      = 0;
            }else if (strcmp(cmd, "seek") == 0) {

                if (!arg || !*arg) {
                    fprintf(stderr, "zeroplay: seek requires a position in ms\n");
                    continue;
                }

                char *end;
                long long value = strtoll(arg, &end, 10);

                if (end == arg || *end != '\0') {
                    fprintf(stderr, "zeroplay: %s is not a valid seek value\n",arg);
                    continue;
                }

                if (player.pipeline_open) {
                    int64_t target_us = value * 1000LL;
                    if (target_us < 0) target_us = 0;
                    if (player.duration_us > 0 && target_us > player.duration_us)
                        target_us = player.duration_us;
                    int was_paused = paused;
                    paused = 0;
                    player_seek(&player, target_us);
                    player.current_pts = target_us;
                    if (was_paused) {
                        paused = 1;
                        if (player.audio_active)
                            audio_pause(&player.audio);
                    }
                }
            } else if (strcmp(cmd, "quit") == 0) {
                g_signal_quit = 1;
            }
        }
        if (osd_visible && osd_deadline_us && now_us() >= osd_deadline_us) {
            osd_visible = 0;
            osd_text[0] = 0;
            drm_subtitle_update(&drm, player.output_idx, NULL);
			player.last_sub_text = NULL;
        }
        if (lr < 0) break;  /* stdin closed — controller gone, exit cleanly */

        if (play_image) {
            if (player.image_end_us == 0) {
                sleep_us(50000);  /* Static image: avoid busy-spinning. */
                continue;
            }
            if (now_us() < player.image_end_us)
                continue;

            /* Fixed-duration image finished (loadloop images have
             * image_end_us == 0 and never reach here). */
            player.image_mode = 0;
            play_image = 0;
            printf("ended\n");
            fflush(stdout);
            continue;
        }

        if (!player.pipeline_open && !play_image) { sleep_us(50000); continue; }

        if (paused)                { sleep_us(10000); continue; }

        PlayerContext *p = &player;

        if (!p->held_frame) {
            void *item = NULL;
            int rc = queue_trypop(&p->frame_queue, &item);
            if (rc == 0) { sleep_us(2000); continue; }
            if (rc < 0) {
                if (p->prev_frame) {
                    vdec_requeue_frame(&p->vdec, p->prev_frame);
                    p->prev_frame = NULL;
                }
                /* End of stream. */
                if (current_loop && current_path[0]) {
                    /* Seamless re-loop: rebuild the pipeline on the same file.
                     * The last frame stays on screen during the swap. */
                    player_close_pipeline(p);
                    if (player_open_video(p, current_path, current_audio, opt) == 0) {
                        if (p->audio_active) audio_pause(&p->audio);
                        player_threads_start(p);
                        audio_started = 0;
                    } else {
                        fprintf(stderr, "zeroplay: re-loop failed for '%s'\n",
                                current_path);
                        current_loop    = 0;
                        current_path[0] = '\0';
                    }
                } else {
                    player_close_pipeline(p);
                    current_path[0] = '\0';
                    printf("ended\n");
                    fflush(stdout);
                }
                continue;
            }
            p->held_frame = (DecodedFrame *)item;
            p->frame_count++;
        }

        DecodedFrame *frame = p->held_frame;

        if (p->frame_count == 1 || p->wall_start == 0)
            p->wall_start = now_us() - frame->pts_us;

        frame = skip_late_frames(p);

        p->current_pts = frame->pts_us;

        if (p->sub_active && p->sub_visible) {
            const char *sub = subtitle_get_active(&p->sub, p->current_pts);
            if (sub != p->last_sub_text) {
                if (!osd_visible)
                    drm_subtitle_update(&drm, p->output_idx, sub);
                p->last_sub_text = sub;
            }
        }

        int64_t due = p->wall_start + frame->pts_us;
        int64_t now = now_us();

        if (due <= now) {
            drm_present(&drm, p->output_idx, frame);
            if (!audio_started && p->audio_active && !paused) {
                audio_resume(&p->audio);
                audio_started = 1;
            }
            p->held_frame = NULL;
            if (p->prev_frame)
                vdec_requeue_frame(&p->vdec, p->prev_frame);
            p->prev_frame = frame;
        } else {
            int64_t sl = due - now;
            if (sl > 2000) sl = 2000;
            if (sl > 0) sleep_us(sl);
        }
    }

    fprintf(stderr, "zeroplay: control mode shutting down\n");
    player_close_pipeline(&player);
    drm_close(&drm);
    return 0;
}

/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    Options opt;
    if (parse_args(argc, argv, &opt) < 0)
        return 1;

    avformat_network_init();

#ifdef HAVE_WEBSOCKET
    if (opt.ws_url && opt.ws_url[0]) {
        if (!opt.device_token || !opt.device_token[0]) {
            fprintf(stderr, "zeroplay: --device-token required with --ws-url\n");
            return 1;
        }
        int ret = run_ws_mode(&opt);
        avformat_network_deinit();
        return ret;
    }
#endif

    if (opt.control) {
        int ret = run_control_mode(&opt);
        avformat_network_deinit();
        return ret;
    }

    DrmContext drm;
    if (drm_open(&drm) < 0)
        return 1;

    int player_count = opt.path_count;
    if (player_count > drm.output_count) {
        fprintf(stderr,
                "zeroplay: %d path(s) given but only %d output(s) connected"
                " — ignoring extra\n",
                player_count, drm.output_count);
        player_count = drm.output_count;
    }

    PlayerContext players[MAX_FILES];
    int opened = 0;
    for (int i = 0; i < player_count; i++) {
        char path[PLAYLIST_ITEM_PATH_SIZE];
        char path_audio[PLAYLIST_ITEM_PATH_SIZE];
        parse_separated_video_audio_url(opt.paths[i], path, path_audio);

        if (player_open(&players[i], path, path_audio, &opt, i, &drm) < 0) {
            fprintf(stderr, "zeroplay: failed to open '%s'\n", opt.paths[i]);
            for (int j = 0; j < opened; j++) player_shutdown(&players[j]);
            drm_close(&drm);
            return 1;
        }
        opened++;
    }

    term_raw();
    signal(SIGINT,  signal_handler);
    signal(SIGTERM, signal_handler);

    for (int i = 0; i < opened; i++)
        if (!players[i].image_mode && players[i].pipeline_open)
            player_threads_start(&players[i]);

    {
        struct sched_param sp = { .sched_priority = 10 };
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    }

    int paused = 0;
    int quit   = 0;
    int selected_output = 0;  /* which output +/-/m apply to; switch with 1-4 */

    while (!quit) {
        if (g_signal_quit) { quit = 1; break; }

        int key = key_poll();

        if (key == 'q' || key == 'Q' || key == 27) { quit = 1; break; }

        if (key >= '1' && key <= '0' + MAX_FILES) {
            int idx = key - '1';
            if (idx < opened) {
                selected_output = idx;
                fprintf(stderr, "zeroplay: output %d selected (vol/mute target)\n",
                        selected_output);
            }
        }

        if (key == 'p' || key == 'P' || key == ' ') {
            paused = !paused;
            for (int i = 0; i < opened; i++) {
                if (players[i].image_mode) continue;
                if (paused) {
                    if (players[i].audio_active) audio_pause(&players[i].audio);
                } else {
                    if (players[i].held_frame)
                        players[i].wall_start =
                            now_us() - players[i].held_frame->pts_us;
                    if (players[i].audio_active) audio_resume(&players[i].audio);
                }
            }
            fprintf(stderr, "zeroplay: %s\n", paused ? "paused" : "playing");
        }

        if (key == '+' || key == '=') {
            if (players[selected_output].audio_active) {
                float v = audio_volume_up(&players[selected_output].audio);
                fprintf(stderr, "zeroplay[%d]: volume %.0f%%\n",
                        selected_output, v * 100.0f);
            }
        }
        if (key == '-' || key == '_') {
            if (players[selected_output].audio_active) {
                float v = audio_volume_down(&players[selected_output].audio);
                fprintf(stderr, "zeroplay[%d]: volume %.0f%%\n",
                        selected_output, v * 100.0f);
            }
        }
        if (key == 'm' || key == 'M') {
            if (players[selected_output].audio_active) {
                int muted = audio_toggle_mute(&players[selected_output].audio);
                fprintf(stderr, "zeroplay[%d]: %s\n",
                        selected_output, muted ? "muted" : "unmuted");
            }
        }

        if (key == '[' || key == ']') {
            int delta = (key == ']') ? 1 : -1;
            if (player_switch_subtitle_track(&players[selected_output], delta) < 0)
                fprintf(stderr, "zeroplay[%d]: no other subtitle track\n", selected_output);
        }
        if (key == 'j' || key == 'k') {
            int delta = (key == 'k') ? 1 : -1;
            if (player_switch_audio_track(&players[selected_output], delta, &opt) < 0)
                fprintf(stderr, "zeroplay[%d]: no other audio track\n", selected_output);
        }
        if (key == 's' || key == 'S') {
            PlayerContext *sp = &players[selected_output];
            if (sp->sub_active) {
                sp->sub_visible = !sp->sub_visible;
                if (!sp->sub_visible)
                    drm_subtitle_update(&drm, sp->output_idx, NULL);
                sp->last_sub_text = NULL;
                fprintf(stderr, "zeroplay[%d]: subtitles %s\n",
                        selected_output, sp->sub_visible ? "on" : "off");
            }
        }

        if (key == 'n' || key == 'N') {
            for (int i = 0; i < opened; i++) {
                player_close_pipeline(&players[i]);
                players[i].image_mode = 0;
                if (player_advance_to_next(&players[i], &drm, &opt) < 0)
                    players[i].eos = 1;
            }
            fprintf(stderr, "zeroplay: skip\n");
        }

        if (key == 'b' || key == 'B') {
            for (int i = 0; i < opened; i++)
                player_go_to_prev(&players[i], &drm, &opt);
            fprintf(stderr, "zeroplay: previous\n");
        }

        if (key == 'o' || key == 'O' || key == 'i' || key == 'I') {
            for (int i = 0; i < opened; i++) {
                if (players[i].image_mode || !players[i].pipeline_open) continue;
                int64_t target = 0;
                int found = (key == 'o' || key == 'O')
                    ? demux_next_chapter(&players[i].demux,
                                         players[i].current_pts, &target)
                    : demux_prev_chapter(&players[i].demux,
                                         players[i].current_pts, &target);
                if (found == 0) {
                    int was_paused = paused;
                    paused = 0;
                    if (was_paused)
                        audio_resume(&players[i].audio);
                    player_seek(&players[i], target);
                    players[i].current_pts = target;
                    if (was_paused) {
                        paused = 1;
                        if (players[i].audio_active)
                            audio_pause(&players[i].audio);
                    }
                }
            }
        }

        if (key == KEY_RIGHT || key == KEY_LEFT ||
            key == KEY_UP    || key == KEY_DOWN) {
            int64_t delta = 0;
            if      (key == KEY_RIGHT) delta = +SEEK_SHORT_US;
            else if (key == KEY_LEFT)  delta = -SEEK_SHORT_US;
            else if (key == KEY_UP)    delta = +SEEK_LONG_US;
            else if (key == KEY_DOWN)  delta = -SEEK_LONG_US;

            int was_paused = paused;
            paused = 0;
            if (was_paused)
                for (int i = 0; i < opened; i++)
                    audio_resume(&players[i].audio);
            for (int i = 0; i < opened; i++) {
                if (players[i].image_mode || !players[i].pipeline_open) continue;
                int64_t target = players[i].current_pts + delta;
                if (target < 0) target = 0;
                if (players[i].duration_us > 0 &&
                    target > players[i].duration_us)
                    target = players[i].duration_us;
                player_seek(&players[i], target);
                players[i].current_pts = target;
            }
            if (was_paused) {
                paused = 1;
                for (int i = 0; i < opened; i++)
                    if (players[i].audio_active) audio_pause(&players[i].audio);
            }
        }

        if (paused) { sleep_us(10000); continue; }

        int64_t next_due = INT64_MAX;
        int     all_eos  = 1;

        for (int i = 0; i < opened; i++) {
            PlayerContext *p = &players[i];
            if (p->eos) continue;
            all_eos = 0;

            if (p->image_mode) {
                if (p->image_end_us > 0 && now_us() >= p->image_end_us) {
                    if (player_advance_to_next(p, &drm, &opt) < 0)
                        p->eos = 1;
                    else
                        next_due = 0;
                } else if (p->image_end_us > 0) {
                    if (p->image_end_us < next_due)
                        next_due = p->image_end_us;
                } else {
                    sleep_us(50000);
                }
                continue;
            }

            if (!p->held_frame) {
                void *item = NULL;
                int rc = queue_trypop(&p->frame_queue, &item);
                if (rc == 0) {
                    next_due = 0;
                    continue;
                }
                if (rc < 0) {
   		     if (p->prev_frame) {
        		vdec_requeue_frame(&p->vdec, p->prev_frame);
        		p->prev_frame = NULL;
		 }
		 if (player_advance_to_next(p, &drm, &opt) < 0)
                        p->eos = 1;
                    else
                        next_due = 0;
                    continue;
                }
                p->held_frame = (DecodedFrame *)item;
                p->frame_count++;
            }

            DecodedFrame *frame = p->held_frame;

            if (p->frame_count == 1 || p->wall_start == 0)
                p->wall_start = now_us() - frame->pts_us;

            frame = skip_late_frames(p);

            p->current_pts = frame->pts_us;

            if (p->sub_active && p->sub_visible) {
                const char *sub = subtitle_get_active(&p->sub, p->current_pts);
                if (sub != p->last_sub_text) {
                    drm_subtitle_update(&drm, p->output_idx, sub);
                    p->last_sub_text = sub;
                }
            }

            int64_t due = p->wall_start + frame->pts_us;
            int64_t now = now_us();

            if (due <= now) {
                drm_present(&drm, p->output_idx, frame);
                p->held_frame = NULL;
                if (p->prev_frame)
                    vdec_requeue_frame(&p->vdec, p->prev_frame);
                p->prev_frame = frame;
            } else {
                if (due < next_due) next_due = due;
            }
        }

        if (all_eos) {
            /* Drain and display any remaining decoded frames before exiting */
            for (int i = 0; i < opened; i++) {
                PlayerContext *p = &players[i];
                /* A player that hit eos via a failed player_advance_to_next()
                 * (skip key, or no next playlist item) already ran
                 * player_close_pipeline() — its frame_queue was destroyed and
                 * any frames still in it reference dmabuf fds vdec_close()
                 * already closed. Only a player that hit eos via its queue
                 * reporting closed+empty (natural end of decode, pipeline
                 * still open) has real frames left to drain here. */
                if (p->image_mode || !p->pipeline_open) continue;
                while (1) {
                    if (p->held_frame) {
                        int64_t due = p->wall_start + p->held_frame->pts_us;
                        int64_t now = now_us();
                        if (due > now) sleep_us(due - now);
                        drm_present(&drm, p->output_idx, p->held_frame);
                        if (p->prev_frame)
                            vdec_requeue_frame(&p->vdec, p->prev_frame);
                        p->prev_frame  = p->held_frame;
                        p->held_frame  = NULL;
                    }
                    void *item = NULL;
                    int rc = queue_trypop(&p->frame_queue, &item);
                    if (rc <= 0) break;
                    p->held_frame = (DecodedFrame *)item;
                }
            }
            break;
        }

        if (next_due != INT64_MAX) {
            int64_t sl = next_due - now_us();
            if (sl > 2000) sl = 2000;
            if (sl > 0)    sleep_us(sl);
        } else {
            sleep_us(2000);
        }
    }

    for (int i = 0; i < opened; i++) player_shutdown(&players[i]);
    drm_close(&drm);

    fprintf(stderr, "have a nice day ;)\n");
    return 0;
}
