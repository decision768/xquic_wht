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

typedef struct server_options_s {
    const char *bind_address;
    const char *certificate_file;
    const char *private_key_file;
    const char *root_path;
    const char *zlog_config_file;
    const char *zlog_category;
    uint32_t accept_timeout_ms;
    uint32_t serve_timeout_ms;
    uint32_t max_connections;
    uint16_t port;
    uint64_t adaptive_warmup_us;
    xqc_ca_config_t ca;
    int ca_supplied;
    netins_udp_observer_config_t observer;
    xqc_arrival_config_t arrival;
    int log_level;
    int scheduler;
    const char *scheduler_name;
} server_options_t;

static void
usage(const char *program)
{
    fprintf(stderr,
        "Usage: %s --root DIR [options]\n"
        "Options:\n"
        "  --telemetry-output PREFIX  Passive observer output prefix\n"
        "  --attempt-id TOKEN         Unique attempt identifier\n"
        "  --telemetry-interval-ms N  Snapshot interval (default 100)\n"
        "  --bind IPv4             Listen address (default 0.0.0.0)\n"
        "  --port PORT             Listen port (default 8443)\n"
        "  --cert FILE             Override built-in TLS; requires --key\n"
        "  --key FILE              Override built-in TLS; requires --cert\n"
        "  --accept-timeout-ms MS  Per-accept timeout; 0 is infinite\n"
        "  --serve-timeout-ms MS   Per-connection timeout; 0 is infinite\n"
        "  --max-connections N     Connections to serve (default 1)\n"
        "  --version               Print experiment version and exit\n"
        "  --scheduler NAME        Sender scheduler, including original_minrtt, peekaboo, blest and ecf (default adaptive)\n"
        "  --adaptive-warmup-seconds SEC  Fixed warmup (ca_adaptive default 0.9 s)\n"
        "  --scheduler ca_adaptive  Cost-aware GET sender. Optional settings:\n"
        "  --ca-baseline-seconds SEC  Prior original_minrtt mean GET FCT (17.516950)\n"
        "  --ca-slack-pct N        Allowed mean FCT increase in percent (5)\n"
        "  --ca-alpha-pct N        Fraction of surplus to trim, 0..100 (50)\n"
        "  --ca-cheap-price N      Price per MiB on rmnet_data0 (1)\n"
        "  --ca-expensive-price N  Price per MiB on usb0 (3)\n"
        "  --adaptive-arrival-mode off|shadow|enforce  (default off)\n"
        "  --adaptive-arrival-KEY VALUE  Configure any arrival v1 field (use underscores)\n"
        "  --log-level N           0=debug, 1=info, 2=warn, 3=error (default 0)\n"
        "  --zlog-config FILE      Enable zlog with this config file\n"
        "  --zlog-category NAME    zlog category (default xquic_mini_api_server)\n",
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
        {"ca_adaptive", NETINS_UDP_SCHEDULER_CA_ADAPTIVE},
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
parse_args(int argc, char **argv, server_options_t *options)
{
    int i;

    memset(options, 0, sizeof(*options));
    options->bind_address = "0.0.0.0";
    options->port = 8443;
    options->observer = (netins_udp_observer_config_t)NETINS_UDP_OBSERVER_CONFIG_INITIALIZER;
    xqc_arrival_config_init(&options->arrival);
    options->scheduler = NETINS_UDP_SCHEDULER_ADAPTIVE;
    options->scheduler_name = "adaptive";
    options->ca = (xqc_ca_config_t)XQC_CA_DEFAULT_CONFIG;
    options->max_connections = 1;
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
        } else if (strncmp(argv[i], "--adaptive-arrival-", 19) == 0) {
            char key[80];
            if (strlen(argv[i] + 19) >= sizeof(key)) return -1;
            strcpy(key, argv[i] + 19);
            for (char *p = key; *p; ++p) if (*p == '-') *p = '_';
            if (need_value(argc, argv, &i, &value) || xqc_arrival_config_option(&options->arrival, key, value)) return -1;
        } else if (strncmp(argv[i], "--ca-", 5) == 0) {
            const char *key = argv[i];
            options->ca_supplied = 1;
            if (need_value(argc, argv, &i, &value) != 0) { return -1; }
            if (!strcmp(key, "--ca-baseline-seconds")) {
                if (netins_udp_parse_seconds_us(value, &options->ca.baseline_us)) { return -1; }
            } else {
                if (*value == '-' || parse_u32(value, UINT32_MAX, &number)) { return -1; }
                if (!strcmp(key, "--ca-slack-pct")) { options->ca.slack_pct = number; }
                else if (!strcmp(key, "--ca-alpha-pct")) { options->ca.alpha_pct = number; }
                else if (!strcmp(key, "--ca-cheap-price")) { options->ca.cheap_price = number; }
                else if (!strcmp(key, "--ca-expensive-price")) { options->ca.expensive_price = number; }
                else { return -1; }
            }
        } else if (strcmp(argv[i], "--adaptive-warmup-seconds") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || netins_udp_parse_seconds_us(value, &options->adaptive_warmup_us) != 0)
            {
                fprintf(stderr, "--adaptive-warmup-seconds requires positive decimal seconds (up to 6 decimal places)\n");
                return -1;
            }
        } else if (strcmp(argv[i], "--scheduler") == 0) {
            if (need_value(argc, argv, &i, &options->scheduler_name) != 0
                || parse_scheduler(options->scheduler_name, &options->scheduler) != 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--bind") == 0) {
            if (need_value(argc, argv, &i, &options->bind_address) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--port") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, 65535, &number) != 0 || number == 0)
            {
                return -1;
            }
            options->port = (uint16_t)number;
        } else if (strcmp(argv[i], "--cert") == 0) {
            if (need_value(argc, argv, &i, &options->certificate_file) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--key") == 0) {
            if (need_value(argc, argv, &i, &options->private_key_file) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--root") == 0) {
            if (need_value(argc, argv, &i, &options->root_path) != 0) {
                return -1;
            }
        } else if (strcmp(argv[i], "--accept-timeout-ms") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, UINT32_MAX,
                    &options->accept_timeout_ms) != 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--serve-timeout-ms") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, UINT32_MAX,
                    &options->serve_timeout_ms) != 0)
            {
                return -1;
            }
        } else if (strcmp(argv[i], "--max-connections") == 0) {
            if (need_value(argc, argv, &i, &value) != 0
                || parse_u32(value, UINT32_MAX,
                    &options->max_connections) != 0
                || options->max_connections == 0)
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

    int has_certificate = options->certificate_file != NULL;
    int has_private_key = options->private_key_file != NULL;
    if (options->scheduler == NETINS_UDP_SCHEDULER_CA_ADAPTIVE) {
        if (!xqc_ca_config_valid(&options->ca)) { return -1; }
        if (!options->adaptive_warmup_us) { options->adaptive_warmup_us = 900000; }
    } else if (options->ca_supplied) {
        return -1;
    }
    if (options->adaptive_warmup_us
        && options->scheduler != NETINS_UDP_SCHEDULER_CA_ADAPTIVE
        && options->scheduler != NETINS_UDP_SCHEDULER_ADAPTIVE
        && options->scheduler != NETINS_UDP_SCHEDULER_ADAPTIVE_V2)
    {
        fprintf(stderr, "--adaptive-warmup-seconds requires --scheduler adaptive, adaptive-v2 or ca_adaptive\n");
        return -1;
    }
    return xqc_arrival_config_validate(&options->arrival) == 0
        && (options->arrival.mode == XQC_ARRIVAL_OFF || strcmp(options->scheduler_name, "adaptive-v2") == 0)
        && has_certificate == has_private_key
        && options->root_path != NULL
        && (options->zlog_category == NULL
            || options->zlog_config_file != NULL) ? 0 : -1;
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
    int written = snprintf(destination, capacity, "%s", source);
    return written >= 0 && (size_t)written < capacity ? 0 : -1;
}

static int
configure_server(netins_udp_t *server, const server_options_t *options)
{
    netins_udp_logger_config_t logger = NETINS_UDP_LOGGER_CONFIG_INITIALIZER;
    netins_udp_zlog_config_t zlog = NETINS_UDP_ZLOG_CONFIG_INITIALIZER;
    netins_udp_tls_config_t tls = NETINS_UDP_TLS_CONFIG_INITIALIZER;
    int scheduler = options->scheduler;

    if (scheduler == NETINS_UDP_SCHEDULER_CA_ADAPTIVE
        && netins_udp_set_opt(server, NETINS_UDP_OPT_CA_CONFIG,
            &options->ca, sizeof(options->ca)) != 0) { return -1; }

    if (netins_udp_set_opt(server, NETINS_UDP_OPT_ADAPTIVE_WARMUP_US,
            &options->adaptive_warmup_us, sizeof(options->adaptive_warmup_us)) != 0) { return -1; }

    if (netins_udp_set_opt(server, NETINS_UDP_OPT_ADAPTIVE_ARRIVAL_V1,
            &options->arrival, sizeof(options->arrival)) != 0) return -1;
    if (options->observer.enabled && netins_udp_set_opt(server, NETINS_UDP_OPT_OBSERVER_V2,
        &options->observer, sizeof(options->observer)) != 0) { return -1; }
    logger.callback = api_logger;
    logger.user_data = stderr;
    logger.minimum_level = options->log_level;

    if (netins_udp_set_opt(server, NETINS_UDP_OPT_LOGGER,
            &logger, sizeof(logger)) != 0
        || netins_udp_set_opt(server, NETINS_UDP_OPT_SCHEDULER,
            &scheduler, sizeof(scheduler)) != 0
        || netins_udp_set_opt(server, NETINS_UDP_OPT_ACCEPT_TIMEOUT_MS,
            &options->accept_timeout_ms,
            sizeof(options->accept_timeout_ms)) != 0)
    {
        return -1;
    }
    if (options->certificate_file != NULL) {
        if (copy_option_string(tls.certificate_file,
                sizeof(tls.certificate_file), options->certificate_file) != 0
            || copy_option_string(tls.private_key_file,
                sizeof(tls.private_key_file), options->private_key_file) != 0)
        {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (netins_udp_set_opt(server, NETINS_UDP_OPT_TLS,
                &tls, sizeof(tls)) != 0)
        {
            return -1;
        }
    }
    if (options->zlog_config_file != NULL) {
        zlog.enabled = 1;
        zlog.minimum_level = options->log_level;
        if (copy_option_string(zlog.config_file, sizeof(zlog.config_file),
                options->zlog_config_file) != 0
            || copy_option_string(zlog.category, sizeof(zlog.category),
                options->zlog_category != NULL
                    ? options->zlog_category
                    : "xquic_mini_api_server") != 0)
        {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (netins_udp_set_opt(server, NETINS_UDP_OPT_ZLOG,
                &zlog, sizeof(zlog)) != 0)
        {
            return -1;
        }
    }
    return 0;
}

int
main(int argc, char **argv)
{
    server_options_t options;
    netins_udp_t *server = NULL;
    uint32_t served = 0;
    int initialized = 0;
    int exit_code = EXIT_FAILURE;

#ifdef NETINS_UDP_EXPERIMENT_VERSION
    printf("[experiment] %s role=server api_release=%s\n",
        NETINS_UDP_EXPERIMENT_VERSION, NETINS_UDP_API_RELEASE_VERSION);
#else
    printf("[mini-api] role=server api_release=%s\n",
        NETINS_UDP_API_RELEASE_VERSION);
#endif
    printf("[BUILD] netins_udp_mini_api_server | scheduler-switch-v1 | compiled=%s %s\n",
        __DATE__, __TIME__);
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
        puts("{\"transport_schema\":2,\"event_schema\":1,\"hol_event_accounting\":true,\"segmented_writer\":true,\"observer_revision\":2,\"clock_domain\":\"CLOCK_MONOTONIC\",\"task_checkpoint\":true,\"get_task_confirmation\":true,\"adaptive_arrival_schema\":1,\"adaptive_v2\":true,\"adaptive_metrics_revision\":1}");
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
    if (netins_udp_init() != 0) {
        perror("netins_udp_init");
        goto done;
    }
    initialized = 1;

    server = netins_udp_new(NETINS_UDP_ROLE_SERVER);
    if (server == NULL) {
        perror("netins_udp_new");
        goto done;
    }
    if (configure_server(server, &options) != 0) {
        print_handle_error(server, "configure");
        goto done;
    }
    if (netins_udp_listen(server, options.bind_address, options.port) != 0) {
        print_handle_error(server, "listen");
        goto done;
    }

    printf("listening address=%s port=%" PRIu16
           " root=%s scheduler=%s\n",
        options.bind_address, options.port, options.root_path,
        options.scheduler_name);
    printf("adaptive_warmup mode=%s configured_us=%" PRIu64 "\n",
        options.adaptive_warmup_us ? "fixed_duration" : "legacy_thresholds",
        options.adaptive_warmup_us);
    printf("source_build_id=%s\n", xqc_arrival_source_build_id());
    printf("adaptive_arrival scheduler=%s mode=%s model=%s\n", options.scheduler_name,
        xqc_arrival_mode_name(options.arrival.mode), XQC_ARRIVAL_MODEL);
    const xqc_arrival_config_t *arrival = &options.arrival;
    printf("adaptive_arrival_config predict_horizon_us=%u max_defer_episode_us=%u max_defer_stream_us=%u "
           "recheck_interval_us=%u gain_margin_floor_us=%u gain_margin_rtt_ratio=%.9g "
           "min_valid_rate_samples=%u rate_sample_capacity=%u ack_batch_capacity=%u min_ack_batches=%u "
           "max_sim_events_per_path=%u max_waiting_streams=%u schedule_scan_budget=%u prediction_log_limit_per_s=%u\n",
        arrival->predict_horizon_us, arrival->max_defer_episode_us, arrival->max_defer_stream_us,
        arrival->recheck_interval_us, arrival->gain_margin_floor_us, arrival->gain_margin_rtt_ratio,
        arrival->min_valid_rate_samples, arrival->rate_sample_capacity, arrival->ack_batch_capacity,
        arrival->min_ack_batches, arrival->max_sim_events_per_path, arrival->max_waiting_streams,
        arrival->schedule_scan_budget, arrival->prediction_log_limit_per_s);
    fflush(stdout);
    while (served < options.max_connections) {
        netins_udp_t *connection = netins_udp_accept(server);
        netins_udp_serve_config_t serve = NETINS_UDP_SERVE_CONFIG_INITIALIZER;

        if (connection == NULL) {
            print_handle_error(server, "accept");
            goto done;
        }

        serve.root_path = options.root_path;
        serve.timeout_ms = options.serve_timeout_ms;
        if (netins_udp_serve(connection, &serve) != 0) {
            print_handle_error(connection, "serve");
            netins_udp_close(connection);
            goto done;
        }

        (void)netins_udp_shutdown(connection);
        netins_udp_close(connection);
        ++served;
        printf("served connection=%" PRIu32 "/%" PRIu32 "\n",
            served, options.max_connections);
    }
    exit_code = EXIT_SUCCESS;

done:
    if (server != NULL) {
        (void)netins_udp_shutdown(server);
        netins_udp_close(server);
    }
    if (initialized) {
        if (netins_udp_cleanup() != 0) {
            perror("netins_udp_cleanup");
            exit_code = EXIT_FAILURE;
        }
    }
    return exit_code;
}
