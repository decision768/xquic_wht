#ifndef XQC_MINI_CLIENT_H
#define XQC_MINI_CLIENT_H

#include <ctype.h>
#include <stdio.h>
#include <errno.h>
#include <memory.h>
#include <stdint.h>
#include <xquic/netins_udp.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <event2/event.h>
#include <xquic/xquic.h>
#include "mini_observer.h"
#include <xquic/xqc_http3.h>
#include <xquic/xquic_typedef.h>
#include <zlog.h>

#ifdef XQC_SYS_WINDOWS
#pragma comment(lib,"ws2_32.lib")
#pragma comment(lib,"event.lib")
#pragma comment(lib, "Iphlpapi.lib")
#pragma comment(lib, "Bcrypt.lib")
#include "../tests/getopt.h"
#else
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <netdb.h>
#include <getopt.h>
#endif


#include "platform.h"
#include "common.h"
#include "mini_stream_poc.h"
#include "mini_client_cb.h"


#define DEFAULT_IP   "10.12.54.143"
#define DEFAULT_PORT 8443
#define DEFAULT_HOST "test.xquic.com"
#define MINI_CONFIG_FILE "client_config.txt"


#define SESSION_TICKET_BUF_MAX_SIZE 8192
#define TRANSPORT_PARAMS_MAX_SIZE 8192
#define TOKEN_MAX_SIZE 8192
#define MAX_PATH_CNT 8
#define XQC_MINI_DEFAULT_PATH_CNT 2
#if MAX_PATH_CNT > XQC_MAX_PATHS_COUNT
#error "MAX_PATH_CNT exceeds the XQUIC transport path limit"
#endif
#define XQC_MINI_MAX_STREAMS 16
#define XQC_MINI_DEFAULT_POST_CONCURRENCY 4
#define XQC_MINI_DEFAULT_GET_CONCURRENCY  8
#define XQC_PACKET_BUF_LEN 65536
#define XQC_MINI_PATH_ID_INVALID ((uint64_t)-1)
#define XQC_MINI_INTERFACE_NAME_MAX_LEN 64
#define XQC_SOCKET_READ_BUDGET_PER_EVENT 32
#define XQC_MINI_PATH_RETRY_INTERVAL_USEC 200000
#define XQC_MINI_PATH_RETRY_FAST_INTERVAL_USEC 20000
#define XQC_MINI_PATH_PROBE_PING_INTERVAL_USEC 200000
#define XQC_MINI_PATH_WAIT_MAX_ROUNDS 5
#define XQC_MINI_TRANSPORT_PATH_STATE_ACTIVE 2
#define XQC_MINI_TIMEOUT_DEFER_CHECK_USEC 200000
#define XQC_MINI_CLI_WRITE_QUEUE_MAX_TASKS 2048
#define XQC_MINI_CLI_WRITE_QUEUE_MAX_BYTES (128ULL * 1024 * 1024)
#define XQC_MINI_RX_HIST_BUCKETS 8
#define SESSION_TICKET_FILE         "session_ticket"
#define TRANSPORT_PARAMS_FILE       "transport_params"
#define TOKEN_FILE                  "token"

#define LOG_PATH "clog.log"
#define KEY_PATH "ckeys.log"
#define OUT_DIR  "."

/**
 * net config definition
 * net config is those arguments about socket information
 * all configuration on net should be put under this section
 */

typedef struct xqc_mini_cli_net_config_s {
    int                 conn_timeout;
    xqc_usec_t          last_socket_time;

    int                 multi_interface_cnt;
    char                multi_interface[MAX_PATH_CNT][XQC_MINI_INTERFACE_NAME_MAX_LEN];
    int                 kernel_sndbuf;
    int                 kernel_revbuf;
    size_t              user_send_buf_size;
    size_t              user_recv_buf_size;
    size_t              stream_range_size;



    // /* server addr info */
    // struct sockaddr    *addr;
    // socklen_t           addr_len;
    char                server_addr[64];
    unsigned short      server_port;
} xqc_mini_cli_net_config_t;

/**
 * quic config definition
 * quic config is those arguments required by quic features, including connection settings, ssl configs, etc.
 * all configuration on quic should be put under this section
 */

typedef struct xqc_mini_cli_quic_config_s {
    /* cipher config */
    char        ciphers[CIPHER_SUIT_LEN];
    char        groups[TLS_GROUPS_LEN];

    /* connection ssl config */
    char        session_ticket[SESSION_TICKET_BUF_MAX_SIZE];
    int         session_ticket_len;
    char        transport_parameter[TRANSPORT_PARAMS_MAX_SIZE];
    int         transport_parameter_len;

    char        token[TOKEN_MAX_SIZE];
    int         token_len;
    
    int         no_encryption;

    /* multipath */
    int         multipath;     // mp option, 0: disable, 1: enable
    char        mp_sched[32];  // mp scheduler name
    int         mp_diag;
    uint32_t    mp_diag_interval_ms;
    uint64_t    adaptive_warmup_us;
    uint32_t    damps_deadline_ms;
    netins_udp_damps_experiment_t experiment;
    double      cadamps_price[2], cadamps_budget;

    /* congestion control */
    CC_TYPE     cc;             // cc algrithm, bbr/cubic
} xqc_mini_cli_quic_config_t;

/**
 * the environment config definition
 * environment config is those arguments about IO inputs and outputs
 * all configuration on environment should be put under this section
 */

typedef struct xqc_mini_cli_env_config_s {
    /* log config */
    char log_path[PATH_LEN];
    int use_zlog;
    int disable_file_logging;
    int zlog_minimum_level;
    int zlog_level_filter_enabled;
    char zlog_conf[PATH_LEN];
    char zlog_category[64];


    /* tls certificates */
    char private_key_file[PATH_LEN];
    char cert_file[PATH_LEN];

    /* key export */
    char key_out_path[PATH_LEN];

    /* output file */
    char out_file_dir[PATH_LEN];

    /* download target */
    char download_path[PATH_LEN];

     /* download request path */
    char download_target[PATH_LEN];

    /* upload source */
    char upload_path[PATH_LEN];

} xqc_mini_cli_env_config_t;


/**
 * the request config definition
 * request config is those arguments about request information
 * all configuration on request should be put under this section
 */
typedef struct xqc_mini_cli_req_config_s {
    char            path[RESOURCE_LEN];         /* request path */
    char            scheme[8];                  /* request scheme, http/https */
    REQUEST_METHOD  method;
    char            host[256];                  /* request host */
    // char            auth[AUTHORITY_LEN];
    char            url[URL_LEN];               /* original url */
} xqc_mini_cli_req_config_t;


typedef struct xqc_mini_cli_args_s {
    /* network args */
    xqc_mini_cli_net_config_t   net_cfg;

    /* xquic args */
    xqc_mini_cli_quic_config_t  quic_cfg;

    /* environment args */
    xqc_mini_cli_env_config_t   env_cfg;

    /* request args */
    xqc_mini_cli_req_config_t   req_cfg;

    /* request stream count */
    int                         req_stream_cnt;

    /* payload size for POST body; 0 means use existing file size */
    size_t                      send_data_len;

    /* API connections establish transport before a transfer task is supplied. */
    int                         defer_transfer_setup;
    int                         disable_0rtt_storage;

    /* Dedicated H3 Extended Bytestream POC; disabled for file/API mode. */
    xqc_mini_stream_poc_config_t stream_poc;

    /* Public data-stream API mode; selected before connecting. */
    netins_udp_observer_config_t observer_config;
    int                         stream_api_enabled;
} xqc_mini_cli_args_t;


typedef struct xqc_mini_cli_ctx_s {
    struct event_base   *eb;

    xqc_mini_cli_args_t *args;      // client arguments for current context

    xqc_engine_t        *engine;    // xquic engine for current context
    struct event        *ev_engine;

    int                 log_fd;
    int                 keylog_fd;

    zlog_category_t    *zlog_cat;
    
} xqc_mini_cli_ctx_t;

struct xqc_mini_cli_user_conn_s;
typedef struct xqc_mini_cli_rx_batch_s xqc_mini_cli_rx_batch_t;

typedef struct xqc_mini_cli_rx_hist_s {
    uint64_t                buckets[XQC_MINI_RX_HIST_BUCKETS];
    uint64_t                count;
    uint64_t                max;
} xqc_mini_cli_rx_hist_t;

typedef struct xqc_mini_cli_rx_path_diag_s {
    uint64_t                event_count;
    uint64_t                batch_call_count;
    uint64_t                eagain_count;
    uint64_t                packet_count;
    uint64_t                byte_count;
    uint64_t                batch_max;
    uint64_t                process_error_count;
    xqc_usec_t              last_service_time;
    xqc_mini_cli_rx_hist_t  service_gap;
} xqc_mini_cli_rx_path_diag_t;

typedef struct xqc_mini_cli_user_path_s {
    struct xqc_mini_cli_user_conn_s *user_conn;
    int                     fd;
    int                     get_local_addr;
    int                     is_active;
    int                     prepared;
    uint64_t                path_id;
    struct sockaddr        *local_addr;
    socklen_t               local_addrlen;
    struct sockaddr        *peer_addr;
    socklen_t               peer_addrlen;

    struct event            *ev_socket;
    char                    interface_name[XQC_MINI_INTERFACE_NAME_MAX_LEN];
    //用于测试路径是否失效
    int                     consecutive_write_failures;
    int                     disabled_for_session; /* Sticky until the next connection. */
    xqc_mini_cli_rx_batch_t *rx_batch;
    int                     rx_release_pending;
    xqc_mini_cli_rx_path_diag_t rx_diag;

} xqc_mini_cli_user_path_t;


typedef struct xqc_mini_cli_write_task_s {
    off_t                           offset;
    size_t                          data_len;
    struct xqc_mini_cli_write_task_s *next;
    unsigned char                   data[];
} xqc_mini_cli_write_task_t;

typedef struct xqc_mini_cli_diag_stats_s {
    uint64_t                rx_arbiter_calls;
    uint64_t                rx_arbiter_empty_calls;
    uint64_t                rx_fair_round_count;
    uint64_t                rx_round_packet_count;
    uint64_t                rx_datagram_count;
    uint64_t                rx_byte_count;
    uint64_t                finish_recv_count;
    uint64_t                rx_reentry_skip_count;
    uint64_t                rx_deferred_release_count;
    xqc_usec_t              rx_last_finish_recv_us;
    uint64_t                socket_ev_read_count;
    uint64_t                socket_ev_write_count;
    xqc_mini_cli_rx_hist_t  rx_callback_us;
    xqc_mini_cli_rx_hist_t  finish_gap_us;
    xqc_mini_cli_rx_hist_t  dispatch_delay_us;
    uint64_t                pwrite_count;
    uint64_t                pwrite_total_bytes;
    uint64_t                pwrite_max_us;
    uint64_t                fsync_us;
    uint64_t                async_write_enqueue_count;
    uint64_t                async_write_enqueue_bytes;
    uint64_t                async_write_queue_max_depth;
    uint64_t                async_write_queue_max_bytes;
    uint64_t                async_write_wait_max_us;
    uint64_t                last_log_us;
} xqc_mini_cli_diag_stats_t;


typedef struct xqc_mini_cli_user_conn_s {
    xqc_cid_t               cid;
    xqc_h3_conn_t          *h3_conn;
    mini_observer_t        *observer;
    char                    get_task_id[192];
    int                     get_task_needs_confirmation;
    int                     get_confirmation_result;

    xqc_mini_cli_ctx_t     *ctx;

    xqc_mini_cli_user_path_t paths[MAX_PATH_CNT];
    int                     active_path_cnt;

    int                     target_requests;
    int                     max_concurrent_requests;
    int                     next_stream_index;
    int                     active_requests;
    int                     completed_requests;
    int                     total_requests_known;
    size_t                  send_file_size;
    char                    send_file_path[PATH_LEN];
    

    xqc_usec_t              upload_start_time;
    xqc_usec_t              upload_end_time;
    int                     upload_finished_streams;
    size_t                  upload_total_bytes;

    int                     download_fd;
    pthread_t               download_write_thread;
    int                     download_write_thread_running;
    int                     download_write_stop;
    int                     download_write_error;
    pthread_mutex_t         download_write_lock;
    pthread_cond_t          download_write_cond;
    pthread_cond_t          download_write_space_cond;
    pthread_cond_t          download_write_empty_cond;
    xqc_mini_cli_write_task_t *download_write_head;
    xqc_mini_cli_write_task_t *download_write_tail;
    size_t                  download_write_queue_depth;
    size_t                  download_write_queue_bytes;
    size_t                  download_write_inflight;
    char                    download_path[PATH_LEN];
    size_t                  download_total_bytes;
    size_t                  download_expected_bytes;
    size_t                  download_received_bytes;
    int                     download_progress_percent;
    int                     download_finished_streams;
    xqc_usec_t              download_first_body_time;
    xqc_usec_t              download_last_body_time;
    int                     download_get_submitted;
    uint64_t                download_first_get_submit_us;
    int                     ca_feedback;
    uint64_t                ca_stream_id, ca_report_us;
    uint64_t                download_last_body_us;

    int                     next_fallback_path_index;
    int                     handshake_finished;
    int                     requests_launched;
    int                     path_wait_rounds_after_handshake;
    xqc_usec_t              last_path_probe_ping_time;
    int                     timeout_defer_count;
    int                     auto_start_requests;
    int                     connection_closed;
    int                     last_error_code;
    int                     transfer_active;
    int                     transfer_finished;
    int                     transfer_io_complete;
    int                     transfer_error_code;
    xqc_usec_t              transfer_start_time;
    xqc_usec_t              transfer_end_time;
    uint64_t                transfer_observer_start_us;
    int                     transfer_observer_terminal_recorded;
    int                     transfer_observer_checkpoint_result;



    struct event            *ev_timeout;
    struct event            *ev_path_retry;
    int                     rx_next_path_index;
    int                     rx_arbiter_running;
    int                     rx_shutdown;
    int                     rx_free_pending;
    int                     rx_last_budget_active_paths;
    int                     rx_last_budget_io_ready_paths;
    int                     rx_last_budget_packets_per_path;

    xqc_mini_cli_diag_stats_t diag_stats;

    /* Owned by mini_stream_poc_client.c when stream_poc.enabled is set. */
    void                   *stream_poc_state;

    /* Owned by mini_stream_backend.c while a public stream is active. */
    void                   *stream_api_state;


} xqc_mini_cli_user_conn_t;

struct xqc_mini_cli_user_stream_s;
void xqc_mini_cli_observer_extra(void *);
int xqc_mini_cli_send_get_confirmation(struct xqc_mini_cli_user_stream_s *);
void xqc_mini_cli_diag_maybe_log(xqc_mini_cli_user_conn_t *user_conn,
    const char *scene, int force);
void xqc_mini_cli_diag_record_pwrite(xqc_mini_cli_user_conn_t *user_conn,
    size_t bytes, xqc_usec_t cost_us);
void xqc_mini_cli_diag_record_fsync(xqc_mini_cli_user_conn_t *user_conn,
    xqc_usec_t cost_us);
int xqc_mini_cli_start_async_writer(xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_async_pwrite(xqc_mini_cli_user_conn_t *user_conn,
    const unsigned char *data, size_t data_len, off_t offset);
int xqc_mini_cli_flush_async_writer(xqc_mini_cli_user_conn_t *user_conn);
void xqc_mini_cli_stop_async_writer(xqc_mini_cli_user_conn_t *user_conn);

typedef struct xqc_mini_cli_user_stream_s {
    xqc_mini_cli_user_conn_t   *user_conn;
    int                         stream_index;
    int                         get_confirmation;
    int                         get_confirmation_headers;

    /* send file*/
    FILE                  *send_body_fp;
    FILE                   *recv_body_fp;
    unsigned char          *send_buffer;
    size_t                 total_sent;
    size_t                 file_size;
    size_t                 buffered_len;
    size_t                 buffered_sent;
    size_t                 chunk_offset;
    size_t                 recv_offset;
    

    /* stat for IO */
    size_t                      send_body_len;
    size_t                      recv_body_len;
    size_t                      expected_content_length;
    int                         recv_fin;
    int                         download_accounted;
    int                         slot_released;
    xqc_msec_t                  start_time;
    int                         send_finished;


    /* h3 request content */
    xqc_h3_request_t           *h3_request;

    xqc_http_headers_t          h3_hdrs;
    uint8_t                     hdr_sent;

    char                       *send_body_buff;
    int                         send_body_size;
    size_t                      send_offset;

    char                        header_content_length[32];
    char                        header_stream_index[16];
    char                        header_stream_count[16];
    char                        header_stream_offset[32];
    char                        header_total_size[32];
    
    char                        recv_file_path[PATH_LEN];
    int                         response_status;

} xqc_mini_cli_user_stream_t;



void xqc_mini_cli_init_engine_ssl_config(xqc_engine_ssl_config_t *ssl_cfg, xqc_mini_cli_args_t *args);
void xqc_mini_cli_try_create_paths(xqc_mini_cli_user_conn_t *user_conn);

void xqc_mini_cli_init_callback(xqc_engine_callback_t *cb, xqc_transport_callbacks_t *tcb, xqc_mini_cli_args_t *args);

int xqc_mini_cli_init_xquic_engine(xqc_mini_cli_ctx_t *ctx, xqc_mini_cli_args_t *args);

void xqc_mini_cli_convert_text_to_sockaddr(int type,
    const char *addr_text, unsigned int port,
    struct sockaddr **saddr, socklen_t *saddr_len);

void xqc_mini_cli_init_args(xqc_mini_cli_args_t *args);

int xqc_mini_cli_init_ctx(xqc_mini_cli_ctx_t *ctx, xqc_mini_cli_args_t *args);

int xqc_mini_cli_init_env(xqc_mini_cli_ctx_t *ctx, xqc_mini_cli_args_t *args);

xqc_scheduler_callback_t xqc_mini_cli_get_sched_cb(xqc_mini_cli_args_t *args);
xqc_cong_ctrl_callback_t xqc_mini_cli_get_cc_cb(xqc_mini_cli_args_t *args);
void xqc_mini_cli_init_conn_settings(xqc_conn_settings_t *settings, xqc_mini_cli_args_t *args);

int xqc_mini_cli_init_alpn_ctx(xqc_mini_cli_ctx_t *ctx);
int xqc_mini_cli_init_engine_ctx(xqc_mini_cli_ctx_t *ctx);

void xqc_mini_cli_free_ctx(xqc_mini_cli_ctx_t *ctx);

void xqc_mini_cli_init_0rtt(xqc_mini_cli_args_t *args);

void xqc_mini_cli_init_conn_ssl_config(xqc_conn_ssl_config_t *conn_ssl_config, xqc_mini_cli_args_t *args);

int xqc_mini_cli_format_h3_req(xqc_http_header_t *headers,xqc_mini_cli_req_config_t* req_cfg, size_t body_len,xqc_mini_cli_user_stream_t *user_stream);
int xqc_mini_cli_send_h3_headers(xqc_mini_cli_user_stream_t *user_stream);

int xqc_mini_cli_request_send(xqc_h3_request_t *h3_request, xqc_mini_cli_user_stream_t *user_stream);

int xqc_mini_cli_send_h3_req(xqc_mini_cli_user_conn_t *user_conn, xqc_mini_cli_user_stream_t *user_stream, int stream_index);

int xqc_mini_cli_init_socket(xqc_mini_cli_user_path_t *user_path);

void xqc_mini_cli_socket_write_handler(xqc_mini_cli_user_path_t *user_path, int fd);

void xqc_mini_cli_socket_read_handler(xqc_mini_cli_user_path_t *user_path, int fd);

static void xqc_mini_cli_socket_event_callback(int fd, short what, void *arg);
int xqc_mini_cli_init_xquic_connection(xqc_mini_cli_user_conn_t *user_conn);

int xqc_mini_cli_main_process(xqc_mini_cli_user_conn_t *user_conn, xqc_mini_cli_ctx_t *ctx);
xqc_mini_cli_user_conn_t *xqc_mini_cli_user_conn_create(xqc_mini_cli_ctx_t *ctx);

void xqc_mini_cli_free_user_conn(xqc_mini_cli_user_conn_t *user_conn);
void xqc_mini_cli_on_connection_finish(xqc_mini_cli_user_conn_t *user_conn);

int xqc_mini_cli_parse_cmd_args(xqc_mini_cli_args_t *args, int argc, char *argv[]);
int xqc_mini_cli_load_config_file(xqc_mini_cli_args_t *args, const char *path);

/* Stable array slot span; use this for paths[] iteration and index arithmetic. */
int xqc_mini_cli_get_configured_path_slot_count(
    xqc_mini_cli_user_conn_t *user_conn);
/* Dynamic non-disabled path cardinality; do not use this as a paths[] bound. */
int xqc_mini_cli_get_target_path_count(xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_has_pending_path(xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_get_required_get_path_count(xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_get_ready_path_count(xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_paths_ready_for_requests(xqc_mini_cli_user_conn_t *user_conn);

int xqc_mini_cli_launch_requests(xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_try_schedule_requests(xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_prepare_transfer(xqc_mini_cli_user_conn_t *user_conn,
    REQUEST_METHOD method, const char *local_path, const char *remote_path,
    int stream_concurrency);
void xqc_mini_cli_set_transfer_error(
    xqc_mini_cli_user_conn_t *user_conn, int error_code);
void xqc_mini_cli_mark_transfer_io_complete(
    xqc_mini_cli_user_conn_t *user_conn);
void xqc_mini_cli_maybe_finish_transfer(
    xqc_mini_cli_user_conn_t *user_conn);
int xqc_mini_cli_finish_transfer_observation(
    xqc_mini_cli_user_conn_t *user_conn, int error_code);
void xqc_mini_cli_schedule_path_retry(xqc_mini_cli_user_conn_t *user_conn, xqc_usec_t delay_us);

void xqc_mini_cli_release_path_io(xqc_mini_cli_user_path_t *path, const char *reason);
#endif
