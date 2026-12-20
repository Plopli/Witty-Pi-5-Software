#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include "wp5d_api.h"
#include "wp5lib.h"
#include "wp5rpc.h"


#define ADMIN_TURN_RPI_OFF      1
#define ADMIN_RPI_POWERING_OFF  2
#define ADMIN_RPI_REBOOTING     3

#define SHUTDOWN_CMD            "sudo shutdown -h now"

#define PID_FILE_PATH           "/run/wp5d.pid"


typedef struct {
    const char *pid_file;
    const char *socket_path;
    const char *write_group;
    bool disable_socket;
    int tick_interval_ms; /* <= 0 defaults to 1000 ms */
    void (*poll_sleep_fn)(void *ctx);
    void (*shutdown_fn)(void *ctx);
    void (*on_ready_fn)(void *ctx);
    void *ctx;
    int max_iterations; /* <= 0 means run indefinitely */
    Wp5dAuthConfig auth_override;
    bool has_auth_override;
} Wp5dConfig;


static volatile sig_atomic_t g_stop_requested = 0;
static volatile sig_atomic_t g_stop_signal = 0;
static int g_sig_pipe[2] = {-1, -1};


/**
 * Request graceful shutdown (safe from signal handlers and other threads).
 */
static void wp5d_request_stop(void) {
    g_stop_requested = 1;
    if (g_sig_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
}


/**
 * Async-signal-safe signal handler for SIGINT and SIGTERM.
 */
static void handle_signal(int signum) {
    g_stop_signal = signum;
    wp5d_request_stop();
}


static void default_shutdown(void *ctx) {
    (void)ctx;
    int rc = system(SHUTDOWN_CMD);
    (void)rc;
}


static int detect_wittypi_model(int i2c_dev) {
    if (i2c_dev < 0) {
        return MODEL_UNKNOWN;
    }

    int fw_id = i2c_get_impl(i2c_dev, I2C_FW_ID, false);
    switch (fw_id) {
        case FW_ID_WITTYPI_5:
            return MODEL_WITTYPI_5;
        case FW_ID_WITTYPI_5_MINI:
            return MODEL_WITTYPI_5_MINI;
        case FW_ID_WITTYPI_5_L3V7:
            return MODEL_WITTYPI_5_L3V7;
        default:
            return MODEL_UNKNOWN;
    }
}


static uint64_t daemon_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}


static void run_hardware_tick(Wp5dRuntime *rt, bool *should_exit) {
    *should_exit = false;

    if (rt->i2c_dev < 0) {
        rt->i2c_dev = open_i2c_device();
        if (rt->i2c_dev < 0) {
            return;
        }
    }

    int model = detect_wittypi_model(rt->i2c_dev);
    if (model != rt->cur_model && model > MODEL_UNKNOWN && model < wittypi_models_count) {
        rt->cur_model = model;
        print_log("Connected to %s\n", wittypi_models[model]);

        /* Synchronize time once */
        DateTime dt;
        if (get_rtc_time(&dt) && is_time_valid(&dt)) {
            print_log("RTC has valid time, write RTC time into system...\n");
            if (rtc_to_system()) {
                print_log("Done :)\n");
            } else {
                print_log("Failed :(\n");
            }
        } else {
            print_log("RTC has invalid time, write system time into RTC...\n");
            if (system_to_rtc()) {
                print_log("Done :)\n");
            } else {
                print_log("Failed :(\n");
            }
        }

        int reason = get_startup_reason();
        print_log("Startup reason: %s\n", action_reasons[reason >= action_reasons_count ? ACTION_REASON_UNKNOWN : reason]);
    }
    if (model == MODEL_UNKNOWN) {
        return;
    }

    /* Poll for shutdown request / implicitly send heartbeat */
    if (i2c_get(rt->i2c_dev, I2C_ADMIN_SHUTDOWN) == ADMIN_TURN_RPI_OFF) {
        print_log("Detected shutdown request, clearing and shutdown...\n");

        if (!i2c_set(rt->i2c_dev, I2C_ADMIN_SHUTDOWN, 0)) {
            print_log("Failed clearing shutdown request.\n");
        }

        int reason = get_shutdown_reason();
        print_log("Shutdown reason: %s\n", action_reasons[reason >= action_reasons_count ? ACTION_REASON_UNKNOWN : reason]);

        rt->shutdown_fn(rt->ctx);
        *should_exit = true;
        return;
    }

    /* Refresh cached status snapshot */
    Wp5StatusSnapshot snap;
    if (wp5_read_status(rt->i2c_dev, &snap) == 0) {
        rt->cached_status = snap;
        rt->has_cached_status = true;
    }
}


static int wp5d_main_impl(int argc, char *argv[], const Wp5dConfig *cfg) {
    const char *pid_file = (cfg && cfg->pid_file) ? cfg->pid_file : PID_FILE_PATH;
    const char *sock_path = (cfg && cfg->socket_path) ? cfg->socket_path : NULL;
    const char *write_group_cli = (cfg && cfg->write_group) ? cfg->write_group : NULL;
    bool disable_socket = (cfg && cfg->disable_socket);
    int tick_ms = (cfg && cfg->tick_interval_ms > 0) ? cfg->tick_interval_ms : 1000;
    void (*poll_sleep_fn)(void *ctx) = cfg ? cfg->poll_sleep_fn : NULL;
    void (*shutdown_fn)(void *ctx) = (cfg && cfg->shutdown_fn) ? cfg->shutdown_fn : default_shutdown;
    void (*on_ready_fn)(void *ctx) = cfg ? cfg->on_ready_fn : NULL;
    void *ctx = cfg ? cfg->ctx : NULL;
    int max_iterations = cfg ? cfg->max_iterations : 0;

    bool do_poweroff = false;
    bool do_reboot = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--poweroff") == 0) {
            do_poweroff = true;
        } else if (strcmp(argv[i], "--reboot") == 0) {
            do_reboot = true;
        } else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--write-group") == 0 && i + 1 < argc) {
            write_group_cli = argv[++i];
        }
    }

    if (!sock_path) {
        const char *env_sock = getenv("WP5D_SOCKET");
        sock_path = (env_sock && *env_sock) ? env_sock : WP5D_DEFAULT_SOCKET_PATH;
    }

    /* Process --poweroff and --reboot BEFORE touching PID file or signaling
     * any running wp5d daemon instance. Try the daemon Unix socket first so a
     * live wp5d serializes the I2C write; fall back to direct I2C only when
     * the socket is unavailable (e.g., late systemd shutdown). */
    if (do_poweroff || do_reboot) {
        const char *action = do_reboot ? "reboot" : "poweroff";
        uint8_t code = do_reboot ? ADMIN_RPI_REBOOTING : ADMIN_RPI_POWERING_OFF;
        if (!disable_socket) {
            Wp5RpcError rpc_err;
            int rrc = wp5rpc_notify_power(sock_path, action, &rpc_err);
            if (rrc == 0) {
                return 0;
            }
            if (!rpc_err.is_transport_error) {
                print_log("power.notify failed: %s (%s)\n", rpc_err.code, rpc_err.message);
                return 1;
            }
        }
        return i2c_set(-1, I2C_ADMIN_SHUTDOWN, code) ? 0 : 1;
    }

    /* Resolve write-group auth before starting daemon */
    Wp5dAuthConfig auth;
    memset(&auth, 0, sizeof(auth));
    if (cfg && cfg->has_auth_override) {
        auth = cfg->auth_override;
    } else {
        char err_buf[256] = "";
        int arc = wp5d_auth_resolve_write_group(write_group_cli, getenv("WP5D_WRITE_GROUP"),
                                                &auth, err_buf, sizeof(err_buf));
        if (arc != 0) {
            print_log("Configuration error: %s\n", err_buf[0] ? err_buf : strerror(-arc));
            return EXIT_FAILURE;
        }
    }

    /* Check for existing daemon instance */
    FILE *fp = fopen(pid_file, "r");
    if (fp != NULL) {
        char line[32];
        if (fgets(line, sizeof(line), fp) != NULL) {
            pid_t existing_pid = (pid_t)atoi(line);
            fclose(fp);

            if (existing_pid > 0 && existing_pid != getpid()) {
                if (kill(existing_pid, 0) == 0) {
                    if (kill(existing_pid, SIGINT) == 0) {
                        print_log("Sent SIGINT to PID=%d\n", existing_pid);
                    } else {
                        print_log("Sending SIGINT failed.\n");
                    }
                } else {
                    print_log("PID file %s (PID=%d) is outdated, deleting it...\n", pid_file, existing_pid);
                    unlink(pid_file);
                }
            } else {
                print_log("PID file %s has invalid PID, deleting it...\n", pid_file);
                unlink(pid_file);
            }
        } else {
            print_log("Can not read PID file %s, deleting it...\n", pid_file);
            fclose(fp);
            unlink(pid_file);
        }
    }

    /* Save PID to file */
    pid_t current_pid = getpid();
    print_log("Witty Pi 5 daemon V%s started. PID = %d\n", SOFTWARE_VERSION_STR, current_pid);
    fp = fopen(pid_file, "w");
    if (fp == NULL) {
        print_log("Can not write to PID file: %s\n", pid_file);
        return EXIT_FAILURE;
    }
    fprintf(fp, "%d", current_pid);
    fclose(fp);
    bool wrote_pid_file = true;

    /* Create self-pipe for async-signal-safe poll() wakeup */
    if (pipe2(g_sig_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        g_sig_pipe[0] = -1;
        g_sig_pipe[1] = -1;
    }

    /* Reset stop flags and register async-signal-safe SIGINT/SIGTERM handlers */
    g_stop_requested = 0;
    g_stop_signal = 0;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* Open Unix domain control socket (unless disabled for unit tests) */
    Wp5dApiServer api;
    memset(&api, 0, sizeof(api));
    api.listen_fd = -1;
    if (!disable_socket) {
        int src = wp5d_api_open(&api, sock_path, &auth);
        if (src != 0) {
            print_log("Failed to open API socket %s: %s\n", sock_path, strerror(-src));
            if (g_sig_pipe[0] >= 0) { close(g_sig_pipe[0]); g_sig_pipe[0] = -1; }
            if (g_sig_pipe[1] >= 0) { close(g_sig_pipe[1]); g_sig_pipe[1] = -1; }
            unlink(pid_file);
            return EXIT_FAILURE;
        }
        print_log("Listening on API socket %s (write_group_enabled=%d, gid=%u)\n",
                  sock_path, auth.write_group_enabled ? 1 : 0, (unsigned int)auth.write_gid);
    }

    /* Print system and Raspberry Pi information */
    print_sys_info();
    print_pi_info();

    /* Initialize runtime state */
    Wp5dRuntime rt;
    memset(&rt, 0, sizeof(rt));
    rt.i2c_dev = open_i2c_device();
    rt.cur_model = MODEL_UNKNOWN;
    rt.shutdown_fn = shutdown_fn;
    rt.ctx = ctx;

    if (disable_socket && poll_sleep_fn != NULL) {
        /* Legacy sleep-hook mode used by unit tests (tests/test_wp5d.c) */
        int iterations = 0;
        if (on_ready_fn) on_ready_fn(ctx);
        while (!g_stop_requested) {
            if (max_iterations > 0 && iterations >= max_iterations) {
                break;
            }
            iterations++;
            poll_sleep_fn(ctx);
            if (g_stop_requested) break;
            bool should_exit = false;
            run_hardware_tick(&rt, &should_exit);
            if (should_exit) break;
        }
    } else {
        /* Production poll() event loop */
        bool should_exit = false;
        run_hardware_tick(&rt, &should_exit);
        if (on_ready_fn) on_ready_fn(ctx);

        uint64_t next_tick_ms = daemon_mono_ms() + (uint64_t)tick_ms;
        int iterations = 0;
        while (!g_stop_requested && !should_exit) {
            if (max_iterations > 0 && iterations >= max_iterations) {
                break;
            }

            uint64_t now = daemon_mono_ms();
            int timeout_ms = (now >= next_tick_ms) ? 0 : (int)(next_tick_ms - now);
            if (timeout_ms > tick_ms) timeout_ms = tick_ms;

            struct pollfd pfds[WP5D_MAX_CLIENTS + 2];
            int cmap[WP5D_MAX_CLIENTS + 2];
            int nfds = 0;
            int sig_idx = -1;

            if (g_sig_pipe[0] >= 0) {
                sig_idx = nfds;
                pfds[nfds].fd = g_sig_pipe[0];
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                cmap[nfds] = -2;
                nfds++;
            }

            int api_start = nfds;
            int api_count = 0;
            if (!disable_socket && api.listen_fd >= 0) {
                api_count = wp5d_api_fill_pollfds(&api, pfds + nfds, (WP5D_MAX_CLIENTS + 2) - nfds, cmap + nfds);
                nfds += api_count;
            }

            int prc = poll(pfds, (nfds_t)nfds, timeout_ms);
            if (prc < 0 && errno != EINTR) {
                print_log("poll() error: %s\n", strerror(errno));
                break;
            }

            if (sig_idx >= 0 && (pfds[sig_idx].revents & POLLIN)) {
                char drain[16];
                while (read(g_sig_pipe[0], drain, sizeof(drain)) > 0) {}
                break;
            }

            if (prc > 0 && api_count > 0) {
                wp5d_api_handle_events(&api, pfds, cmap, api_start, api_count, &rt);
            }

            if (daemon_mono_ms() >= next_tick_ms) {
                iterations++;
                run_hardware_tick(&rt, &should_exit);
                next_tick_ms = daemon_mono_ms() + (uint64_t)tick_ms;
            }
        }
    }

    if (g_stop_requested) {
        print_log("Caught signal %d\n", (int)g_stop_signal);
        print_log("Exit now.\n");
    }

    wp5d_api_close(&api);
    close_i2c_device(rt.i2c_dev);
    if (g_sig_pipe[0] >= 0) { close(g_sig_pipe[0]); g_sig_pipe[0] = -1; }
    if (g_sig_pipe[1] >= 0) { close(g_sig_pipe[1]); g_sig_pipe[1] = -1; }
    if (wrote_pid_file) {
        unlink(pid_file);
    }
    return 0;
}


#ifndef WP5D_TEST_BUILD
int main(int argc, char *argv[]) {
    return wp5d_main_impl(argc, argv, NULL);
}
#endif
