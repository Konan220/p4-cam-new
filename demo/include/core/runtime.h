#ifndef CAMERA_APP_RUNTIME_H
#define CAMERA_APP_RUNTIME_H

#include "core/config.h"
#include <pthread.h>
#include <signal.h>

typedef struct {
    int active;
    pthread_t thread;
} app_thread_state_t;

typedef int (*app_event_sink_fn)(void *userdata, const char *json);

typedef struct app_context {
    app_config_t config;
    char config_path[APP_PATH_MAX];
    char exec_path[APP_PATH_MAX];
    volatile sig_atomic_t stop_requested;
    volatile sig_atomic_t network_ready;
    volatile sig_atomic_t business_ready;
    volatile sig_atomic_t ota_handoff_requested;
    pthread_mutex_t lock;
    pthread_mutex_t event_lock;
    app_event_sink_fn event_sink;
    void *event_sink_userdata;

    app_thread_state_t platform;
    app_thread_state_t signaling;
    app_thread_state_t ota;
    app_thread_state_t voice;
    app_thread_state_t watchdog;
    app_thread_state_t media;

    int ota_busy;
    char ota_url[APP_TEXT_LARGE];
    char ota_sha256[APP_TEXT_MEDIUM];
    long long ota_expected_size;
} app_context_t;

void app_context_init(app_context_t *ctx);
void app_context_request_stop(app_context_t *ctx);
int app_runtime_start(app_context_t *ctx);
void app_runtime_stop(app_context_t *ctx);
void app_runtime_loop(app_context_t *ctx);

#endif
