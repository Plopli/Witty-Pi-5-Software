#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include "wp5lib.h"


#define ADMIN_TURN_RPI_OFF      1
#define ADMIN_RPI_POWERING_OFF  2
#define ADMIN_RPI_REBOOTING     3

#define SHUTDOWN_CMD            "sudo shutdown -h now"

#define PID_FILE_PATH           "/run/wp5d.pid"


typedef struct {
    const char *pid_file;
    void (*poll_sleep_fn)(void *ctx);
    void (*shutdown_fn)(void *ctx);
    void *ctx;
    int max_iterations; /* <= 0 means run indefinitely */
} Wp5dConfig;


static volatile sig_atomic_t g_stop_requested = 0;
static volatile sig_atomic_t g_stop_signal = 0;


/**
 * Async-signal-safe signal handler for SIGINT and SIGTERM.
 */
static void handle_signal(int signum) {
    g_stop_signal = signum;
    g_stop_requested = 1;
}


static void default_poll_sleep(void *ctx) {
    (void)ctx;
    sleep(1);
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


static int wp5d_main_impl(int argc, char *argv[], const Wp5dConfig *cfg) {
    const char *pid_file = (cfg && cfg->pid_file) ? cfg->pid_file : PID_FILE_PATH;
    void (*poll_sleep_fn)(void *ctx) = (cfg && cfg->poll_sleep_fn) ? cfg->poll_sleep_fn : default_poll_sleep;
    void (*shutdown_fn)(void *ctx) = (cfg && cfg->shutdown_fn) ? cfg->shutdown_fn : default_shutdown;
    void *ctx = cfg ? cfg->ctx : NULL;
    int max_iterations = cfg ? cfg->max_iterations : 0;

    /* Process --poweroff and --reboot BEFORE touching PID file or signaling
     * any running wp5d daemon instance. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--poweroff") == 0) {
            return i2c_set(-1, I2C_ADMIN_SHUTDOWN, ADMIN_RPI_POWERING_OFF) ? 0 : 1;
        }
        if (strcmp(argv[i], "--reboot") == 0) {
            return i2c_set(-1, I2C_ADMIN_SHUTDOWN, ADMIN_RPI_REBOOTING) ? 0 : 1;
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

    /* Print system and Raspberry Pi information */
    print_sys_info();
    print_pi_info();

    /* Main loop: reuse a single I2C descriptor instead of reopening each poll */
    int i2c_dev = open_i2c_device();
    int cur_model = MODEL_UNKNOWN;
    int iterations = 0;

    while (!g_stop_requested) {
        if (max_iterations > 0 && iterations >= max_iterations) {
            break;
        }
        iterations++;

        poll_sleep_fn(ctx);
        if (g_stop_requested) {
            break;
        }

        if (i2c_dev < 0) {
            i2c_dev = open_i2c_device();
            if (i2c_dev < 0) {
                continue;
            }
        }

        /* Try to connect Witty Pi */
        int model = detect_wittypi_model(i2c_dev);
        if (model != cur_model && model > MODEL_UNKNOWN && model < wittypi_models_count) {
            cur_model = model;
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

            /* Print startup reason once */
            int reason = get_startup_reason();
            print_log("Startup reason: %s\n", action_reasons[reason >= action_reasons_count ? ACTION_REASON_UNKNOWN : reason]);
        }
        if (model == MODEL_UNKNOWN) {
            continue;
        }

        /* Poll for shutdown request / implicitly send heartbeat */
        if (i2c_get(i2c_dev, I2C_ADMIN_SHUTDOWN) == ADMIN_TURN_RPI_OFF) {
            print_log("Detected shutdown request, clearing and shutdown...\n");

            if (!i2c_set(i2c_dev, I2C_ADMIN_SHUTDOWN, 0)) {
                print_log("Failed clearing shutdown request.\n");
            }

            /* Print shutdown reason */
            int reason = get_shutdown_reason();
            print_log("Shutdown reason: %s\n", action_reasons[reason >= action_reasons_count ? ACTION_REASON_UNKNOWN : reason]);

            shutdown_fn(ctx);
            break;
        }
    }

    if (g_stop_requested) {
        print_log("Caught signal %d\n", (int)g_stop_signal);
        print_log("Exit now.\n");
    }

    close_i2c_device(i2c_dev);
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
