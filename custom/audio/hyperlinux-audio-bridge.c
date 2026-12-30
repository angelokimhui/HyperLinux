/*
 * HyperLinux Android AAudio bridge.
 *
 * The SM8750 downstream ALSA card on Xiaomi 15 (dada) is a control-only
 * card: every PCM uses snd-soc-dummy-dai/snd-soc-dummy and has no DMA
 * buffer.  Real speaker playback goes through AudioReach/GSL, which is what
 * Android's audio HAL drives.  This helper reads raw S16_LE stereo 48 kHz PCM
 * from a FIFO fed by PipeWire's libpipewire-module-pipe-tunnel and forwards
 * it to Android's audioserver through AAudio, so native Linux apps can play
 * through the cs35l43 speaker amplifiers while HyperOS is frozen.
 */
#include <aaudio/AAudio.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define BRIDGE_RATE 48000
#define BRIDGE_CHANNELS 2
#define BRIDGE_FRAMES 480
#define BRIDGE_FRAME_BYTES (BRIDGE_CHANNELS * sizeof(int16_t))
#define BRIDGE_BUF_BYTES (BRIDGE_FRAMES * BRIDGE_FRAME_BYTES)

static volatile sig_atomic_t g_running = 1;

static void on_signal(int sig)
{
    (void)sig;
    g_running = 0;
}

static void log_line(const char *msg)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(stderr, "[%ld.%03ld] %s\n", (long)ts.tv_sec,
            (long)(ts.tv_nsec / 1000000L), msg);
    fflush(stderr);
}

static void sleep_ms(unsigned int ms)
{
    struct timespec req;
    req.tv_sec = ms / 1000U;
    req.tv_nsec = (long)(ms % 1000U) * 1000000L;
    while (g_running && nanosleep(&req, &req) < 0 && errno == EINTR) {
    }
}

static int open_fifo_wait(const char *path)
{
    int fd;

    while (g_running) {
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0)
            return fd;
        if (errno == ENOENT) {
            sleep_ms(100);
            continue;
        }
        if (errno == EINTR)
            continue;
        fprintf(stderr, "open %s: %s\n", path, strerror(errno));
        fflush(stderr);
        sleep_ms(250);
    }
    return -1;
}

static AAudioStream *open_aaudio(void)
{
    AAudioStreamBuilder *builder = NULL;
    AAudioStream *stream = NULL;
    aaudio_result_t r;

    r = AAudio_createStreamBuilder(&builder);
    if (r != AAUDIO_OK || !builder) {
        fprintf(stderr, "AAudio_createStreamBuilder: %s\n",
                AAudio_convertResultToText(r));
        return NULL;
    }
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(builder, BRIDGE_CHANNELS);
    AAudioStreamBuilder_setSampleRate(builder, BRIDGE_RATE);
    AAudioStreamBuilder_setPerformanceMode(builder,
                                           AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
    r = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (r != AAUDIO_OK || !stream) {
        fprintf(stderr, "AAudio openStream: %s\n",
                AAudio_convertResultToText(r));
        return NULL;
    }
    fprintf(stderr,
            "aaudio: opened rate=%d channels=%d format=%d buffer_frames=%d\n",
            AAudioStream_getSampleRate(stream),
            AAudioStream_getChannelCount(stream),
            AAudioStream_getFormat(stream),
            AAudioStream_getBufferSizeInFrames(stream));
    fflush(stderr);
    r = AAudioStream_requestStart(stream);
    if (r != AAUDIO_OK) {
        fprintf(stderr, "AAudio requestStart: %s\n",
                AAudio_convertResultToText(r));
        AAudioStream_close(stream);
        return NULL;
    }
    return stream;
}

int main(int argc, char **argv)
{
    const char *fifo = argc > 1 ? argv[1] : "/run/hyperlinux/audio.pcm";
    struct sigaction sa;
    AAudioStream *stream;
    unsigned char buf[BRIDGE_BUF_BYTES + 8];
    size_t carry = 0;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    log_line("starting");
    stream = open_aaudio();
    if (!stream) {
        log_line("failed to open AAudio stream");
        return 1;
    }

    while (g_running) {
        int fd = open_fifo_wait(fifo);
        if (fd < 0)
            break;
        fprintf(stderr, "bridge: reading %s\n", fifo);
        fflush(stderr);
        carry = 0;
        while (g_running) {
            ssize_t n = read(fd, buf + carry, sizeof(buf) - carry);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                fprintf(stderr, "read %s: %s\n", fifo, strerror(errno));
                break;
            }
            if (n == 0)
                break; /* writer closed; wait for PipeWire to recreate it */

            size_t have = carry + (size_t)n;
            size_t frames = have / BRIDGE_FRAME_BYTES;
            carry = have % BRIDGE_FRAME_BYTES;
            if (frames == 0)
                continue;

            int32_t off = 0;
            int32_t total = (int32_t)frames;
            const int16_t *samples = (const int16_t *)buf;
            while (off < total && g_running) {
                int32_t w = AAudioStream_write(stream, samples + off * BRIDGE_CHANNELS,
                                               total - off, 1000000000LL);
                if (w < 0) {
                    fprintf(stderr, "AAudio write: %s\n",
                            AAudio_convertResultToText(w));
                    g_running = 0;
                    break;
                }
                off += w;
            }
            if (carry > 0)
                memmove(buf, buf + frames * BRIDGE_FRAME_BYTES, carry);
        }
        close(fd);
    }

    AAudioStream_requestStop(stream);
    AAudioStream_close(stream);
    log_line("stopped");
    return 0;
}
