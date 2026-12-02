#include <xquic/xqc_observer_clock.h>
#include <xquic/netins_udp.h>
#include "netins_udp_cli.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

typedef struct client_options_s {
    const char *host;
    const char *local_path;
    const char *remote_path;
    const char *server_name;
    const char *zlog_config_file;
    const char *zlog_category;
    const char *interfaces[NETINS_UDP_MAX_INTERFACES];
    uint32_t interface_count;
    uint32_t timeout_ms;
    uint32_t repeat_count;
    uint32_t get_confirm_timeout_ms;
    uint16_t port;
    uint64_t adaptive_warmup_us;
    int direction;
    int scheduler;
    int congestion_control;
    netins_udp_observer_config_t observer;
    int log_level;
} client_options_t;

static void
usage(const char *program)
{
    fprintf(stderr,
        "Usage: %s --get|--post --local FILE --remote /PATH [options]\n"
        "Options:\n"
        "  --telemetry-output PREFIX  Passive observer output prefix\n"
        "  --attempt-id TOKEN         Unique attempt identifier\n"
        "  --telemetry-interval-ms N  Snapshot interval (default 100)\n"
        "  --host IPv4             Server address (default 127.0.0.1)\n"
        "  --port PORT             Server port (default 8443)\n"
        "  --interface NAME        Client interface; repeat up to 8 times\n"
        "  --server-name NAME      TLS SNI name\n"
        "  --scheduler NAME        POST scheduler: default|minrtt|original_minrtt|backup|balanced|rap|act|\n"
        "                          bandwidth|fastprobe|fastprobe5|fastprobe10|\n"
        "                          fastprobe20|fastonly|adaptive|peekaboo|blest|ecf;\n"
        "                          default balanced;\n"
        "                          GET uses adaptive\n"
        "  --cc NAME               default|cubic|bbr\n"
        "  --adaptive-warmup-seconds SEC  Fixed local adaptive warmup, e.g. 0.1 or 1; GET data sender is server\n"
        "  --timeout-ms MS         Transfer timeout; nonzero also sets connect timeout\n"
        "  --repeat N              Sequential tasks on one connection (default 1); repeated GET waits for peer confirmation\n"
        "  --get-confirm-timeout-ms MS  Wait budget per repeated GET (default 15000)\n"
        "  --version               Print experiment version and exit\n"
        "  --log-level N           0=debug, 1=info, 2=warn, 3=error (default 0)\n"
        "  --zlog-config FILE      Enable zlog with this config file\n"
        "  --zlog-category NAME    zlog category (default xquic_mini_api_client)\n",
        program);
}

static int
parse_u32(const char *text, uint32_t maximum, uint32_t *out)
{
    char *end = NULL;
    unsigned long value;

    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value > maximum) {
        return -1;
    }

    *out = (uint32_t)value;
    return 0;
}

static int
parse_scheduler(const char *name, int *out)
{
    static const struct {
        const char *name;
        int value;
    } schedulers[] = {
        {"default", NETINS_UDP_SCHEDULER_DEFAULT},
        {"minrtt", NETINS_UDP_SCHEDULER_MINRTT},
        {"original_minrtt", NETINS_UDP_SCHEDULER_ORIGINAL_MINRTT},
        {"backup", NETINS_UDP_SCHEDULER_BACKUP},
        {"balanced", NETINS_UDP_SCHEDULER_BALANCED},
        {"rap", NETINS_UDP_SCHEDULER_RAP},
        {"act", NETINS_UDP_SCHEDULER_ACT},
        {"bandwidth", NETINS_UDP_SCHEDULER_BANDWIDTH},
        {"fastprobe", NETINS_UDP_SCHEDULER_FASTPROBE},
        {"fastprobe5", NETINS_UDP_SCHEDULER_FASTPROBE5},
        {"fastprobe10", NETINS_UDP_SCHEDULER_FASTPROBE10},
        {"fastprobe20", NETINS_UDP_SCHEDULER_FASTPROBE20},
        {"fastonly", NETINS_UDP_SCHEDULER_FASTONLY},
        {"adaptive", NETINS_UDP_SCHEDULER_ADAPTIVE},
        {"adaptive-v2", NETINS_UDP_SCHEDULER_ADAPTIVE_V2},
        {"peekaboo", NETINS_UDP_SCHEDULER_PEEKABOO},
        {"blest", NETINS_UDP_SCHEDULER_BLEST},
        {"ecf", NETINS_UDP_SCHEDULER_ECF},
    };
    size_t i;

    for (i = 0; i < sizeof(schedulers) / sizeof(schedulers[0]); ++i) {
        if (strcmp(name, schedulers[i].name) == 0) {
            *out = schedulers[i].value;
            return 0;
        }
    }
    return -1;
}

static int
parse_cc(const char *name, int *out)
{
    if (strcmp(name, "default") == 0) {
        *out = NETINS_UDP_CC_DEFAULT;
    } else if (strcmp(name, "cubic") == 0) {
        *out = NETINS_UDP_CC_CUBIC;
    } else if (strcmp(name, "bbr") == 0) {
        *out = NETINS_UDP_CC_BBR;
    } else {
        return -1;
    }
    return 0;
}

static int
need_value(int argc, char **argv, int *index, const char **out)
{
    if (*index + 1 >= argc) {
        fprintf(stderr, "%s requires a value\n", argv[*index]);
        return -1;
    }
    *out = argv[++(*index)];
    return 0;
}

static int
parse_args(int argc, char **argv, client_options_t *options)
{
    int i;

    memset(options, 0, sizeof(*options));
    options->host = "127.0.0.1";
    options->port = 8443;
    options->observer = (netins_udp_observer_config_t)NETINS_UDP_OBSERVER_CONFIG_INITIALIZER;
    options->repeat_count = 1;
    options->get_confirm_timeout_ms = 15000;
    options->direction = 0;
    options->scheduler = NETINS_UDP_SCHEDULER_BALANCED;
    options->congestion_control = NETINS_UDP_CC_DEFAULT;
    options->log_level = NETINS_UDP_LOG_DEBUG;

    for (i = 1; i < argc; ++i) {
        const char *value = NULL;
        uint32_t number;

        if (strcmp(argv[i], "--telemetry-output") == 0 || strcmp(argv[i], "--attempt-id") == 0) {
            int output = strcmp(argv[i], "--telemetry-output") == 0;
            if (need_value(argc, argv, &i, &value) != 0) { return -1; }
            char *target = output ? options->observer.output_prefix : options->observer.attempt_id;
            size_t capacity = output ? sizeof(options->observer.output_prefix) : sizeof(options->observer.attempt_id);
            if (strlen(value) >= capacity) { return -1; }
            memcpy(target, value, strlen(value) + 1);
            if (output) { options->observer.enabled = 1; }
        } else if (strcmp(argv[i], "--telemetry-interval-ms") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, 60000, &number) != 0 || number == 0 || number > 60000) { return -1; }
            options->observer.interval_ms = number;
        } else if (strcmp(argv[i], "--get") == 0) {
            options->direction = NETINS_UDP_TRANSFER_GET;
        } else if (strcmp(argv[i], "--post") == 0) {
            options->direction = NETINS_UDP_TRANSFER_POST;
        } else if (strcmp(argv[i], "--host") == 0) {
            if (need_value(argc, argv, &i, &options->host) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--port") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, 65535, &number) != 0 || number == 0)
            {
                return -1;
            }
            options->port = (uint16_t)number;
        } else if (strcmp(argv[i], "--local") == 0) {
            if (need_value(argc, argv, &i, &options->local_path) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--remote") == 0) {
            if (need_value(argc, argv, &i, &options->remote_path) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--server-name") == 0) {
            if (need_value(argc, argv, &i, &options->server_name) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--interface") == 0) {
            if (options->interface_count >= NETINS_UDP_MAX_INTERFACES
                || need_value(argc, argv, &i,
                    &options->interfaces[options->interface_count]) != 0)
            {
                return -1;
            }
            ++options->interface_count;
        } else if (strcmp(argv[i], "--timeout-ms") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, UINT32_MAX, &options->timeout_ms) != 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--get-confirm-timeout-ms") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, UINT32_MAX, &options->get_confirm_timeout_ms) != 0
                || options->get_confirm_timeout_ms == 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--repeat") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, UINT32_MAX,
                    &options->repeat_count) != 0
                || options->repeat_count == 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--adaptive-warmup-seconds") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || netins_udp_parse_seconds_us(value, &options->adaptive_warmup_us) != 0)
            {
                fprintf(stderr, "--adaptive-warmup-seconds requires positive decimal seconds (up to 6 decimal places)\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--scheduler") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_scheduler(value, &options->scheduler) != 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--cc") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_cc(value, &options->congestion_control) != 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--log-level") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, NETINS_UDP_LOG_ERROR, &number) != 0)
            {
                return -1;
            }
            options->log_level = (int)number;
        } else if (strcmp(argv[i], "--zlog-config") == 0) {
            if (need_value(argc, argv, &i,
                    &options->zlog_config_file) != 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--zlog-category") == 0) {
            if (need_value(argc, argv, &i, &options->zlog_category) != 0) {
                return -1;
            }
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            return -1;
        }
    }

    if (options->direction == 0 || options->local_path == NULL
        || options->remote_path == NULL
        || (options->zlog_category != NULL
            && options->zlog_config_file == NULL))
    {
        return -1;
    }
    if (options->direction == NETINS_UDP_TRANSFER_GET) {
        options->scheduler = NETINS_UDP_SCHEDULER_ADAPTIVE;
    }
    if (options->adaptive_warmup_us && options->scheduler != NETINS_UDP_SCHEDULER_ADAPTIVE) {
        fprintf(stderr, "--adaptive-warmup-seconds requires the adaptive scheduler\n");
        return -1;
    }
    return 0;
}

static void
api_logger(void *user_data, int level, const char *message)
{
    FILE *stream = user_data != NULL ? (FILE *)user_data : stderr;
    fprintf(stream, "[mini-api:%d] %s", level, message);
}

static void
print_handle_error(netins_udp_t *handle, const char *operation)
{
    char message[NETINS_UDP_ERROR_MSG_LEN] = {0};
    int code = errno;

    if (handle != NULL) {
        code = netins_udp_get_last_error_code(handle);
        if (netins_udp_get_last_error_msg(handle, message, sizeof(message)) != 0) {
            message[0] = '\0';
        }
    }
    fprintf(stderr, "%s failed: code=%d message=%s\n",
        operation, code, message[0] != '\0' ? message : "unavailable");
}

static int
copy_option_string(char *destination, size_t capacity, const char *source)
{
    int written;

    if (source == NULL) {
        return 0;
    }
    written = snprintf(destination, capacity, "%s", source);
    return written >= 0 && (size_t)written < capacity ? 0 : -1;
}

static int
configure_client(netins_udp_t *client, const client_options_t *options)
{
    if (netins_udp_set_opt(client, NETINS_UDP_OPT_ADAPTIVE_WARMUP_US,
            &options->adaptive_warmup_us, sizeof(options->adaptive_warmup_us)) != 0) { return -1; }
    netins_udp_logger_config_t logger = NETINS_UDP_LOGGER_CONFIG_INITIALIZER;
    netins_udp_zlog_config_t zlog = NETINS_UDP_ZLOG_CONFIG_INITIALIZER;
    netins_udp_interfaces_t interfaces = NETINS_UDP_INTERFACES_INITIALIZER;
    netins_udp_tls_config_t tls = NETINS_UDP_TLS_CONFIG_INITIALIZER;
    uint32_t i;

    if (options->observer.enabled && netins_udp_set_opt(client, NETINS_UDP_OPT_OBSERVER_V2,
        &options->observer, sizeof(options->observer)) != 0) { return -1; }
    logger.callback = api_logger;
    logger.user_data = stderr;
    logger.minimum_level = options->log_level;
    if (netins_udp_set_opt(client, NETINS_UDP_OPT_LOGGER,
            &logger, sizeof(logger)) != 0
        || netins_udp_set_opt(client, NETINS_UDP_OPT_SCHEDULER,
            &options->scheduler, sizeof(options->scheduler)) != 0
        || netins_udp_set_opt(client, NETINS_UDP_OPT_CONGESTION_CONTROL,
            &options->congestion_control,
            sizeof(options->congestion_control)) != 0)
    {
        return -1;
    }
    if (options->zlog_config_file != NULL) {
        zlog.enabled = 1;
        zlog.minimum_level = options->log_level;
        if (copy_option_string(zlog.config_file, sizeof(zlog.config_file),
                options->zlog_config_file) != 0
            || copy_option_string(zlog.category, sizeof(zlog.category),
                options->zlog_category != NULL
                    ? options->zlog_category
                    : "xquic_mini_api_client") != 0)
        {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (netins_udp_set_opt(client, NETINS_UDP_OPT_ZLOG,
                &zlog, sizeof(zlog)) != 0)
        {
            return -1;
        }
    }
    if (options->timeout_ms != 0
        && netins_udp_set_opt(client, NETINS_UDP_OPT_CONNECT_TIMEOUT_MS,
            &options->timeout_ms, sizeof(options->timeout_ms)) != 0)
    {
        return -1;
    }

    if (options->interface_count > 0) {
        interfaces.interface_count = options->interface_count;
        for (i = 0; i < options->interface_count; ++i) {
            if (copy_option_string(interfaces.names[i],
                    sizeof(interfaces.names[i]), options->interfaces[i]) != 0)
            {
                errno = ENAMETOOLONG;
                return -1;
            }
        }
        if (netins_udp_set_opt(client, NETINS_UDP_OPT_INTERFACES,
                &interfaces, sizeof(interfaces)) != 0)
        {
            return -1;
        }
    }

    if (options->server_name != NULL) {
        if (copy_option_string(tls.server_name, sizeof(tls.server_name),
                options->server_name) != 0)
        {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (netins_udp_set_opt(client, NETINS_UDP_OPT_TLS,
                &tls, sizeof(tls)) != 0)
        {
            return -1;
        }
    }

    return 0;
}

static void
print_snapshot(netins_udp_t *client)
{
    netins_udp_snapshot_t snapshot = NETINS_UDP_SNAPSHOT_INITIALIZER;
    uint32_t i;

    if (netins_udp_get_snapshot(client, &snapshot) != 0) {
        print_handle_error(client, "snapshot");
        return;
    }

    printf("connection multipath=%d paths=%" PRIu32
           " active=%" PRIu32 " srtt_us=%" PRIu64
           " inflight=%" PRIu64 "\n",
        netins_udp_is_multipath(client), snapshot.path_count,
        snapshot.active_path_count, snapshot.srtt_us,
        snapshot.bytes_inflight);

    for (i = 0; i < snapshot.path_count; ++i) {
        const netins_udp_path_statis_t *path = &snapshot.paths[i];
        printf("path[%" PRIu32 "] id=%" PRIu64 " state=%d app=%d"
               " iface=%s local=%s peer=%s tx=%" PRIu64
               " rx=%" PRIu64 " srtt_us=%" PRIu64 "\n",
            i, path->path_id, path->path_state, path->app_status,
            path->interface_name, path->local_address, path->peer_address,
            path->bytes_sent, path->bytes_received, path->srtt_us);
    }
}

static void
print_get_fct(const client_options_t *options, uint32_t iteration,
    const netins_udp_transfer_result_t *result, const char *attempt, const char *reason)
{
    uint64_t first = result->reserved[NETINS_UDP_GET_FCT_FIRST_SUBMIT_US];
    uint64_t last = result->reserved[NETINS_UDP_GET_FCT_LAST_BODY_US];
    uint64_t received = result->reserved[NETINS_UDP_GET_FCT_RECEIVED_BYTES];
    uint64_t expected = result->reserved[NETINS_UDP_GET_FCT_EXPECTED_BYTES];

    if (reason == NULL) {
        if (received != expected || received != result->total_bytes) {
            reason = "byte_count_mismatch";
        } else if (first == 0 || last == 0) {
            reason = "missing_timestamp";
        } else if (last < first) {
            reason = "invalid_timestamp_order";
        }
    }

    printf("[get_fct] {\"iteration\":%" PRIu32 ",\"iterations\":%" PRIu32
           ",\"attempt_id\":", iteration, options->repeat_count);
    if (*attempt && attempt[strspn(attempt,
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-")] == '\0') {
        printf("\"%s\"", attempt);
    } else {
        printf("null");
    }
    printf(",\"received_bytes\":%" PRIu64 ",\"expected_bytes\":%" PRIu64,
        received, expected);
    printf(",\"first_get_submit_us\":");
    if (first != 0) {
        printf("%" PRIu64, first);
    } else {
        printf("null");
    }
    printf(",\"last_body_us\":");
    if (last != 0) {
        printf("%" PRIu64, last);
    } else {
        printf("null");
    }
    if (reason == NULL) {
        printf(",\"get_fct_us\":%" PRIu64 ",\"status\":\"ok\"}\n", last - first);
    } else {
        printf(",\"get_fct_us\":null,\"status\":\"%s\"}\n", reason);
    }
}

int
main(int argc, char **argv)
{
    client_options_t options;
    netins_udp_t *client = NULL;
    netins_udp_transfer_t task = NETINS_UDP_TRANSFER_INITIALIZER;
    uint32_t iteration = 0;
    const char *setup_failure = "setup_failed";
    int initialized = 0;
    int exit_code = EXIT_FAILURE;

    printf("[experiment] %s role=client api_release=%s\n",
        NETINS_UDP_EXPERIMENT_VERSION, NETINS_UDP_API_RELEASE_VERSION);
    fflush(stdout);
    if (argc == 2 && strcmp(argv[1], "--observer-clock") == 0) {
        uint64_t mono = xqc_observer_clock_us(), real = xqc_observer_realtime_us();
        char boot[80] = "unknown";
        FILE *boot_file = fopen("/proc/sys/kernel/random/boot_id", "r");
        if (boot_file) { if (!fgets(boot, sizeof(boot), boot_file)) { strcpy(boot, "unknown"); } fclose(boot_file); }
        boot[strcspn(boot, "\r\n")] = 0;
        if (!mono || !real) { return EXIT_FAILURE; }
        printf("{\"observer_revision\":2,\"clock_domain\":\"CLOCK_MONOTONIC\",\"monotonic_us\":%"PRIu64",\"realtime_us\":%"PRIu64",\"boot_id\":\"%s\"}\n",
            mono, real, boot);
        return EXIT_SUCCESS;
    }
    if (argc == 2 && strcmp(argv[1], "--telemetry-capabilities") == 0) {
        puts("{\"transport_schema\":2,\"event_schema\":1,\"hol_event_accounting\":true,\"segmented_writer\":true,\"observer_revision\":2,\"clock_domain\":\"CLOCK_MONOTONIC\",\"task_checkpoint\":true,\"get_task_confirmation\":true,\"adaptive_metrics_revision\":1}");
        return EXIT_SUCCESS;
    }
    if (argc == 2 && strcmp(argv[1], "--version") == 0) {
        printf("source_build_id=%s\n", xqc_arrival_source_build_id());
        return EXIT_SUCCESS;
    }

    if (parse_args(argc, argv, &options) != 0) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    printf("adaptive_warmup mode=%s configured_us=%" PRIu64 "\n",
        options.adaptive_warmup_us ? "fixed_duration" : "legacy_thresholds",
        options.adaptive_warmup_us);

    int confirmed_get = options.direction == NETINS_UDP_TRANSFER_GET && options.repeat_count > 1;
    char attempt[sizeof(options.observer.attempt_id)] = {0};
    char default_attempt[40];
    snprintf(default_attempt, sizeof(default_attempt), "get-%" PRIu64, xqc_observer_realtime_us());
    const char *base_attempt = options.observer.attempt_id[0]
        ? options.observer.attempt_id : default_attempt;
    if (confirmed_get && (base_attempt[strspn(base_attempt,
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-")] != '\0'
        || snprintf(attempt, sizeof(attempt), "%s.%" PRIu32,
                    base_attempt, options.repeat_count) >= (int)sizeof(attempt)))
    {
        fprintf(stderr, "invalid attempt ID for repeated GET\n");
        return EXIT_FAILURE;
    }

    if (netins_udp_init() != 0) {
        perror("netins_udp_init");
        goto done;
    }
    initialized = 1;

    client = netins_udp_new(NETINS_UDP_ROLE_CLIENT);
    if (client == NULL) {
        perror("netins_udp_new");
        goto done;
    }
    if (configure_client(client, &options) != 0) {
        print_handle_error(client, "configure");
        goto done;
    }
    if (netins_udp_connect(client, options.host, options.port) != 0) {
        setup_failure = "connect_failed";
        print_handle_error(client, "connect");
        goto done;
    }

    task.direction = options.direction;
    task.timeout_ms = options.timeout_ms;
    task.local_path = options.local_path;
    task.remote_path = options.remote_path;
    for (iteration = 1; ; ++iteration) {
        netins_udp_transfer_result_t result =
            NETINS_UDP_TRANSFER_RESULT_INITIALIZER;

        if (confirmed_get) {
            snprintf(attempt, sizeof(attempt), "%s.%" PRIu32, base_attempt, iteration);
        }
        const char *task_attempt = confirmed_get ? attempt : options.observer.attempt_id;
        int transfer_ret = confirmed_get
            ? netins_udp_transfer_get_task(client, &task, &result, task_attempt)
            : netins_udp_transfer(client, &task, &result);
        if (task.direction == NETINS_UDP_TRANSFER_GET) {
            const char *reason = NULL;
            if (transfer_ret != 0) {
                reason = netins_udp_get_last_error_code(client) == ETIMEDOUT
                    ? "transfer_timeout" : "transfer_failed";
            }
            print_get_fct(&options, iteration, &result, task_attempt, reason);
        }
        if (transfer_ret != 0) {
            print_handle_error(client, "transfer");
            goto done;
        }

        printf("transfer iteration=%" PRIu32 "/%" PRIu32
               " direction=%s bytes=%" PRIu64
               " fragments=%" PRIu32 "/%" PRIu32
               " elapsed_us=%" PRIu64 " throughput_mbps=%.3f"
               " metric=%s\n",
            iteration, options.repeat_count,
            options.direction == NETINS_UDP_TRANSFER_GET ? "GET" : "POST",
            result.total_bytes, result.completed_fragments,
            result.total_fragments, result.elapsed_us,
            result.throughput_mbps,
            options.direction == NETINS_UDP_TRANSFER_GET
                ? "first_body_to_last_body"
                : "app_submit_not_remote_receive");
        if (confirmed_get) {
            fflush(stdout);
            uint64_t start_us = xqc_observer_clock_us();
            int ret = netins_udp_wait_get_task(client, options.get_confirm_timeout_ms);
            uint64_t wait_us = xqc_observer_elapsed_us(start_us, xqc_observer_clock_us());
            printf("[get_checkpoint] {\"iteration\":%" PRIu32 ",\"attempt_id\":\"%s\","
                   "\"wait_us\":%" PRIu64 ",\"status\":\"%s\"}\n",
                iteration, task_attempt, wait_us, ret == 0 ? "ok" : "failed");
            if (ret != 0) {
                print_handle_error(client, "GET task confirmation");
                goto done;
            }
        }
        if (iteration == options.repeat_count) {
            break;
        }
    }
    print_snapshot(client);
    exit_code = EXIT_SUCCESS;

done:
    if (iteration == 0 && options.direction == NETINS_UDP_TRANSFER_GET) {
        netins_udp_transfer_result_t empty = NETINS_UDP_TRANSFER_RESULT_INITIALIZER;
        if (confirmed_get) {
            snprintf(attempt, sizeof(attempt), "%s.1", base_attempt);
        }
        print_get_fct(&options, 1, &empty,
            confirmed_get ? attempt : options.observer.attempt_id, setup_failure);
    }
    if (client != NULL) {
        (void)netins_udp_shutdown(client);
        netins_udp_close(client);
    }
    if (initialized) {
        if (netins_udp_cleanup() != 0) {
            perror("netins_udp_cleanup");
            exit_code = EXIT_FAILURE;
        }
    }
    return exit_code;
}
