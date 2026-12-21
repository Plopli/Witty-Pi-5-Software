#ifndef WP5D_API_H
#define WP5D_API_H

#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "wp5ops.h"
#include "wp5proto.h"

#define WP5D_DEFAULT_SOCKET_PATH             "/run/wp5d/wp5d.sock"
#define WP5D_MAX_CLIENTS                     16
#define WP5D_CLIENT_IDLE_TIMEOUT_MS          30000
#define WP5D_DEFAULT_RTC_SYNC_INTERVAL_SEC   21600
#define WP5D_DEFAULT_RTC_DRIFT_THRESHOLD_SEC 2
#define WP5D_RTC_SYNC_RETRY_BACKOFF_MS       60000
#define WP5D_OTA_INACTIVITY_TIMEOUT_MS       65000ULL
#define WP5D_OTA_REBOOT_GRACE_MS             2000ULL

typedef struct {
    pid_t pid;
    uid_t uid;
    gid_t gid;
} Wp5PeerCred;

typedef struct {
    bool write_group_enabled;
    gid_t write_gid;
    void *auth_ctx;
    bool (*peer_cred_override_fn)(void *ctx, int client_fd, Wp5PeerCred *out);
    bool (*group_member_fn)(void *ctx, uid_t uid, gid_t target_gid);
} Wp5dAuthConfig;

typedef struct {
    int fd;
    Wp5PeerCred cred;
    char *buf;
    size_t len;
    size_t cap;
    bool overflow;
    uint64_t last_active_ms;
} Wp5dClient;

typedef struct {
    int listen_fd;
    char sock_path[256];
    Wp5dAuthConfig auth;
    Wp5dClient clients[WP5D_MAX_CLIENTS];
} Wp5dApiServer;

typedef struct {
    int i2c_dev;
    int cur_model;
    bool has_cached_status;
    Wp5StatusSnapshot cached_status;
    void (*shutdown_fn)(void *ctx);
    void *ctx;
    bool power_notify_received;
    int power_notify_action; /* 2=poweroff, 3=reboot */

    /* NTP-aware RTC sync hooks & state */
    bool (*ntp_synced_fn)(void *ctx);
    uint64_t (*mono_ms_fn)(void *ctx);
    time_t (*wall_time_fn)(void *ctx);
    int64_t rtc_sync_interval_sec;
    int64_t rtc_drift_threshold_sec;
    bool boot_sync_done;
    bool initial_ntp_sync_done;
    bool has_last_rtc_sync;
    int64_t last_rtc_sync_epoch;
    uint64_t last_drift_check_mono_ms;
    uint64_t next_retry_mono_ms;

    /* Live I2C OTA state */
    bool ota_active;
    uint64_t ota_last_rpc_mono_ms;
    uint64_t ota_reboot_grace_until_ms;
} Wp5dRuntime;

bool wp5d_is_system_clock_synced(void);
bool wp5d_is_system_clock_synced_ex(time_t (*wall_fn)(void *),
                                    bool (*ntp_fn)(void *),
                                    void *ctx);
bool wp5d_runtime_is_ntp_synced(const Wp5dRuntime *rt);
time_t wp5d_runtime_wall_time(const Wp5dRuntime *rt);
uint64_t wp5d_runtime_mono_ms(const Wp5dRuntime *rt);

int wp5d_auth_resolve_write_group(const char *explicit_spec,
                                  const char *env_spec,
                                  Wp5dAuthConfig *out,
                                  char *err_buf,
                                  size_t err_size);
bool wp5d_auth_peer_can_write(const Wp5dAuthConfig *auth, const Wp5PeerCred *cred);

int wp5d_api_open(Wp5dApiServer *srv, const char *sock_path, const Wp5dAuthConfig *auth);
void wp5d_api_close(Wp5dApiServer *srv);
int wp5d_api_fill_pollfds(const Wp5dApiServer *srv, struct pollfd *pfds, int max_pfds, int *client_map);
void wp5d_api_handle_events(Wp5dApiServer *srv, const struct pollfd *pfds, const int *client_map,
                            int start_idx, int count, Wp5dRuntime *rt);

int wp5d_api_dispatch_line(const char *line, size_t len, const Wp5dAuthConfig *auth,
                           const Wp5PeerCred *cred, Wp5dRuntime *rt, Wp5JsonBuf *out);

#endif /* WP5D_API_H */
