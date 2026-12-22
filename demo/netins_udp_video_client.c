/* POST-only video benchmark client. See 文档/视频客户端.md for VDO1. */
#include "video_source.h"
#include "video_metrics.h"
#include <xquic/netins_udp.h>

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

typedef struct {
    const char *host, *profile, *dir, *out, *scheduler;
    uint32_t port, duration, queue, timeout, backlog, damps_ms;
    int algorithm;
    netins_udp_cadamps_config_t cost;
    netins_udp_interfaces_t interfaces;
} options_t;

typedef struct {
    netins_udp_t *client;
    netins_udp_stream_t *stream;
    FILE *metrics, *paths;
} transport_t;

static void
usage(void)
{
    fprintf(stderr, "netins_udp_video_client --server IPv4 [--port 18470]"
        " [--resolution 1080p|2k|4k] [--video-dir ./video] [--duration 180]"
        " [--scheduler adaptive|original_minrtt|blest|ecf|damps|cadamps] [--damps-deadline-ms 50] [--interface NAME]..."
        " [--price IFACE=VALUE --price IFACE=VALUE] [--cadamps-budget 10]"
        " [--queue-frames 30] [--max-backlog-ms 500] [--timeout-ms 60000] [--output NEW_DIR]\n"
        "Fixed 30 fps. Loops automatically until duration (seconds).\n");
}

static int
number(const char *s, uint32_t max, uint32_t *out)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (!n || n > max || *end || errno || *s < '0' || *s > '9') return -1;
    *out = (uint32_t)n;
    return 0;
}

static int
cost_value(const char *s, double max, double *out)
{
    char *end;
    errno = 0;
    double value = strtod(s, &end);
    if (errno || s == end || *end || !(value >= 0 && value <= max)) return -1;
    *out = value;
    return 0;
}

static int
configure_prices(options_t *o, const char **prices, unsigned count)
{
    if (o->interfaces.interface_count != 2 || count == 1) return -1;
    if (!o->cost.budget) o->cost.budget = 10;
    if (!count) {
        prices[0] = "rmnet_data0=1";
        prices[1] = "usb0=3";
    }
    unsigned seen = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const char *eq = strchr(prices[i], '=');
        if (!eq || eq == prices[i]) return -1;
        size_t len = (size_t)(eq - prices[i]);
        unsigned j;
        for (j = 0; j < 2; ++j) {
            const char *name = o->interfaces.names[j];
            if (strlen(name) == len && !strncmp(name, prices[i], len)) break;
        }
        if (j == 2 || (seen & (1u << j))
            || cost_value(eq + 1, 1000000, &o->cost.price[j])) return -1;
        seen |= 1u << j;
    }
    return 0;
}

static int
parse(int argc, char **argv, options_t *o)
{
    const char *prices[2];
    unsigned price_count = 0;
    *o = (options_t){.port = 18470, .dir = "./video", .out = "video_run",
        .profile = "1080p", .duration = 180, .scheduler = "adaptive",
        .queue = 30, .backlog = 500, .timeout = 60000, .interfaces = NETINS_UDP_INTERFACES_INITIALIZER};
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--loop")) continue;
        if (++i >= argc || !argv[i][0]) return -1;
        const char *v = argv[i];
        if (!strcmp(arg, "--server")) o->host = v;
        else if (!strcmp(arg, "--resolution")) o->profile = v;
        else if (!strcmp(arg, "--video-dir")) o->dir = v;
        else if (!strcmp(arg, "--output")) o->out = v;
        else if (!strcmp(arg, "--scheduler")) o->scheduler = v;
        else if (!strcmp(arg, "--port")) {
            if (number(v, 65535, &o->port)) return -1;
        } else if (!strcmp(arg, "--duration")) {
            if (number(v, 86400, &o->duration)) return -1;
        } else if (!strcmp(arg, "--queue-frames")) {
            if (number(v, VIDEO_MAX_QUEUE, &o->queue)) return -1;
        } else if (!strcmp(arg, "--price")) {
            if (price_count == 2) return -1;
            prices[price_count++] = v;
        } else if (!strcmp(arg, "--cadamps-budget")) {
            if (cost_value(v, 6000000, &o->cost.budget) || !o->cost.budget) return -1;
        } else if (!strcmp(arg, "--damps-deadline-ms")) {
            if (number(v, 10000, &o->damps_ms)) return -1;
        } else if (!strcmp(arg, "--max-backlog-ms")) {
            if (number(v, 10000, &o->backlog)) return -1;
        } else if (!strcmp(arg, "--timeout-ms")) {
            if (number(v, 3600000, &o->timeout)) return -1;
        } else if (!strcmp(arg, "--interface")) {
            unsigned n = o->interfaces.interface_count;
            if (n >= NETINS_UDP_MAX_INTERFACES || strlen(v) >= NETINS_UDP_INTERFACE_NAME_LEN
                || strpbrk(v, ",\r\n")) return -1;
            for (unsigned j = 0; j < n; ++j)
                if (!strcmp(o->interfaces.names[j], v)) return -1;
            strcpy(o->interfaces.names[n], v);
            ++o->interfaces.interface_count;
        } else return -1;
    }
    if (!strcmp(o->scheduler, "adaptive")) o->algorithm = NETINS_UDP_SCHEDULER_ADAPTIVE;
    else if (!strcmp(o->scheduler, "original_minrtt")) o->algorithm = NETINS_UDP_SCHEDULER_ORIGINAL_MINRTT;
    else if (!strcmp(o->scheduler, "blest")) o->algorithm = NETINS_UDP_SCHEDULER_BLEST;
    else if (!strcmp(o->scheduler, "ecf")) o->algorithm = NETINS_UDP_SCHEDULER_ECF;
    else if (!strcmp(o->scheduler, "damps")) o->algorithm = NETINS_UDP_SCHEDULER_DAMPS;
    else if (!strcmp(o->scheduler, "cadamps")) o->algorithm = NETINS_UDP_SCHEDULER_CADAMPS;
    else return -1;
    if (o->algorithm == NETINS_UDP_SCHEDULER_CADAMPS) {
        if (configure_prices(o, prices, price_count)) return -1;
    } else if (price_count || o->cost.budget) return -1;
    if (o->algorithm == NETINS_UDP_SCHEDULER_DAMPS || o->algorithm == NETINS_UDP_SCHEDULER_CADAMPS) {
        if (!o->damps_ms) o->damps_ms = 50;
    } else if (o->damps_ms) return -1;
    return o->host ? 0 : -1;
}

static uint64_t
clock_us(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t)) {
        perror("clock_gettime");
        exit(EXIT_FAILURE);
    }
    return (uint64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

static uint64_t monotonic_us(void) { return clock_us(CLOCK_MONOTONIC); }
static uint64_t unix_us(void) { return clock_us(CLOCK_REALTIME); }

static void
wait_until(uint64_t target)
{
    struct timespec ts = {(time_t)(target / 1000000), (long)(target % 1000000) * 1000};
    int rc;
    do {
        rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
    } while (rc == EINTR);
    if (rc) {
        fprintf(stderr, "clock_nanosleep: %s\n", strerror(rc));
        exit(EXIT_FAILURE);
    }
}

static int
connect_video(transport_t *t, const options_t *o)
{
    int enabled = 1, cc = NETINS_UDP_CC_BBR;
    netins_udp_stream_config_t cfg = NETINS_UDP_STREAM_CONFIG_INITIALIZER;
    cfg.direction = NETINS_UDP_STREAM_DIRECTION_CLIENT_TO_SERVER;
    cfg.flags = NETINS_UDP_STREAM_FLAG_NONBLOCK;
    t->client = netins_udp_new(NETINS_UDP_ROLE_CLIENT);
    if (!t->client
        || netins_udp_set_opt(t->client, NETINS_UDP_OPT_STREAM_MODE, &enabled, sizeof(enabled))
        || netins_udp_set_opt(t->client, NETINS_UDP_OPT_SCHEDULER, &o->algorithm, sizeof(o->algorithm))
        || (o->cost.budget && netins_udp_set_opt(t->client, NETINS_UDP_OPT_CADAMPS_CONFIG,
            &o->cost, sizeof(o->cost)))
        || (o->damps_ms && netins_udp_set_opt(t->client, NETINS_UDP_OPT_DAMPS_DEADLINE_MS,
            &o->damps_ms, sizeof(o->damps_ms)))
        || netins_udp_set_opt(t->client, NETINS_UDP_OPT_CONGESTION_CONTROL, &cc, sizeof(cc))
        || (o->interfaces.interface_count && netins_udp_set_opt(t->client,
            NETINS_UDP_OPT_INTERFACES, &o->interfaces, sizeof(o->interfaces)))
        || netins_udp_connect(t->client, o->host, (uint16_t)o->port)
        || netins_udp_stream_open(t->client, &cfg, &t->stream)) return -1;
    return 0;
}

static int
send_bytes(void *ctx, const unsigned char *data, size_t len, size_t *accepted)
{
    transport_t *t = ctx;
    if (!netins_udp_stream_write(t->stream, data, len, 0, accepted)) return 0;
    return errno ? errno : EIO;
}

static int
delivery(void *ctx, uint64_t *offset)
{
    transport_t *t = ctx;
    netins_udp_stream_snapshot_t s = NETINS_UDP_STREAM_SNAPSHOT_INITIALIZER;
    if (netins_udp_stream_get_snapshot(t->stream, &s)
        || !s.reserved[NETINS_UDP_DELIVERY_VALID] || s.last_error) return EIO;
    *offset = s.reserved[NETINS_UDP_DELIVERED_OFFSET];
    return 0;
}

static int
sample(void *ctx, uint64_t elapsed, unsigned queued)
{
    transport_t *t = ctx;
    netins_udp_snapshot_t c = NETINS_UDP_SNAPSHOT_INITIALIZER;
    netins_udp_stream_snapshot_t s = NETINS_UDP_STREAM_SNAPSHOT_INITIALIZER;
    if (netins_udp_stream_get_snapshot(t->stream, &s)
        || netins_udp_get_snapshot(t->client, &c)) return -1;
    fprintf(t->metrics, "%" PRIu64 ",%u,%" PRIu64 ",%" PRIu64 ",%" PRIu64
            ",%u,%u,%u\n", elapsed, queued, s.accepted_bytes, s.send_queue_bytes,
            s.send_queue_high_water, c.packets_sent, c.packets_lost, c.active_path_count);
    for (unsigned i = 0; i < c.path_count && i < NETINS_UDP_MAX_PATHS; ++i) {
        const netins_udp_path_statis_t *p = &c.paths[i];
        fprintf(t->paths, "%" PRIu64 ",%" PRIu64 ",%s,%d,%" PRIu64 ",%" PRIu64
                ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n",
                elapsed, p->path_id, p->interface_name, p->path_state,
                p->bytes_sent, p->reinjected_bytes_sent, p->srtt_us,
                p->reserved[NETINS_UDP_PATH_TX_VALID], p->reserved[NETINS_UDP_PATH_WIRE_BYTES],
                p->reserved[NETINS_UDP_PATH_RETRANS_BYTES]);
    }
    return ferror(t->metrics) || ferror(t->paths) ? -1 : 0;
}

static FILE *
log_file(const char *dir, const char *name)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return NULL;
    }
    return fopen(path, "wx");
}

int
main(int argc, char **argv)
{
    options_t o;
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage();
        return 0;
    }
    if (parse(argc, argv, &o)) {
        usage();
        return 2;
    }
    video_source_t source;
    int err = video_source_open(&source, o.dir, o.profile);
    if (err) {
        fprintf(stderr, "video source %s/%s: %s\n", o.dir, o.profile, strerror(err));
        return 2;
    }

    int failed = 1, initialized = 0;
    FILE *endpoint = NULL;
    transport_t t = {0};
    video_run_t r = {.planned = o.duration * VIDEO_FPS, .capacity = o.queue,
                     .timeout_ms = o.timeout, .backlog_ms = o.backlog, .delivery = delivery};
    video_io_t io = {&t, monotonic_us, unix_us, wait_until, send_bytes, sample};
    netins_udp_stream_result_t result = NETINS_UDP_STREAM_RESULT_INITIALIZER;
    if (mkdir(o.out, 0755)
        || !(endpoint = log_file(o.out, "endpoint.csv"))
        || !(r.log = log_file(o.out, "frame_send.csv"))
        || !(t.metrics = log_file(o.out, "stream_metrics.csv"))
        || !(t.paths = log_file(o.out, "path_metrics.csv"))) {
        perror("create new video output directory and logs");
        goto done;
    }
    fprintf(t.metrics, "elapsed_us,app_frames,accepted_bytes,stream_queue_bytes,"
            "high_water_bytes,packets_sent,packets_lost,active_paths\n");
    fprintf(t.paths, "elapsed_us,path_id,interface,state,bytes_sent,reinjected_bytes_sent,srtt_us,tx_valid,wire_bytes,retrans_bytes\n");
    if (netins_udp_init()) {
        perror("netins init");
        goto done;
    }
    initialized = 1;
    if (connect_video(&t, &o)) {
        perror("video stream connect");
        goto done;
    }
    if (video_endpoint_start(endpoint)) {
        perror("video endpoint sample");
        goto done;
    }
    err = video_send(&source, &r, &io);
    if (err) {
        fprintf(stderr, "video send: %s\n", strerror(err));
        netins_udp_stream_reset(t.stream, 1);
        goto done;
    }
    if (netins_udp_stream_finish(t.stream, o.timeout, &result)) {
        perror("video stream finish");
        goto done;
    }
    if (result.accepted_bytes != r.accepted || result.peer_received_bytes != r.accepted
        || r.sent + r.dropped != r.planned || sample(&t, monotonic_us()-r.origin_us, 0)) {
        fprintf(stderr, "video receipt, frame accounting or final snapshot failed\n");
        goto done;
    }
    if (video_endpoint_sample(endpoint, "finish")) {
        perror("video endpoint sample");
        goto done;
    }
    failed = 0;
done:
    if (endpoint && fclose(endpoint)) failed = 1;
    if (t.stream) netins_udp_stream_close(t.stream);
    if (t.client) netins_udp_close(t.client);
    if (initialized && netins_udp_cleanup()) failed = 1;
    fclose(source.ts);
    if (r.log && fclose(r.log)) failed = 1;
    if (t.metrics && fclose(t.metrics)) failed = 1;
    if (t.paths && fclose(t.paths)) failed = 1;
    if (!failed) {
        FILE *info = log_file(o.out, "client_result.json");
        if (!info) return 1;
        int rc = fprintf(info, "{\"resolution\":\"%s\",\"scheduler\":\"%s\","
            "\"planned\":%u,\"sent\":%u,\"dropped\":%u,\"retries\":%" PRIu64
            ",\"cadamps_budget\":%.17g,\"cadamps_prices\":[%.17g,%.17g]"
            ",\"damps_deadline_ms\":%u,\"max_backlog_ms\":%u,\"expired\":%u,\"inflight_peak\":%u"
            ",\"queue_peak\":%u,\"ts_bytes\":%" PRIu64 ",\"stream_bytes\":%" PRIu64 "}\n",
            o.profile, o.scheduler, r.planned, r.sent, r.dropped, r.retries,
            o.cost.budget, o.cost.price[0], o.cost.price[1],
            o.damps_ms, r.backlog_ms, r.expired, r.inflight_peak, r.peak, r.payload_bytes, r.accepted);
        if (fclose(info) || rc < 0) failed = 1;
    }
    printf("[video_result] success=%d resolution=%s scheduler=%s fps=30 planned=%u"
           " generated=%u sent=%u dropped=%u expired=%u inflight_peak=%u queue_peak=%u retries=%" PRIu64
           " ts_bytes=%" PRIu64 " accepted=%" PRIu64 " peer_received=%" PRIu64 "\n",
           !failed, o.profile, o.scheduler, r.planned, r.generated, r.sent, r.dropped,
           r.expired, r.inflight_peak, r.peak, r.retries, r.payload_bytes, r.accepted, result.peer_received_bytes);
    return failed;
}
