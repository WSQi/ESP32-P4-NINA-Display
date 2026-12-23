#include "web_async.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "tasks.h"

static const char *TAG = "web_async";

#define WEB_ASYNC_QUEUE_DEPTH  4
#define WEB_ASYNC_TASK_STACK   16384   /* TLS handshakes on HTTPS JSON/HA hosts */

typedef struct {
    httpd_req_t   *req;
    web_async_fn_t fn;
    void          *ctx;
    size_t         ctx_size;
} web_async_job_t;

static QueueHandle_t s_queue = NULL;
static TaskHandle_t  s_task = NULL;
static portMUX_TYPE  s_init_mux = portMUX_INITIALIZER_UNLOCKED;

static void async_worker_task(void *arg)
{
    QueueHandle_t q = (QueueHandle_t)arg;
    for (;;) {
        web_async_job_t *job = NULL;
        if (xQueueReceive(q, &job, portMAX_DELAY) != pdTRUE || !job) {
            continue;
        }
        if (job->fn) {
            job->fn(job->req, job->ctx);
        }
        if (job->ctx) {
            /* Scrub tokens/passwords before returning the PSRAM block. */
            memset(job->ctx, 0, job->ctx_size);
            heap_caps_free(job->ctx);
        }
        /* Response is complete (or handler failed): release the async request
         * copy and let httpd reclaim/reuse the socket. */
        if (job->req) {
            httpd_req_async_handler_complete(job->req);
        }
        heap_caps_free(job);
    }
}

esp_err_t web_async_init(void)
{
    portENTER_CRITICAL(&s_init_mux);
    bool ready = (s_queue != NULL && s_task != NULL);
    portEXIT_CRITICAL(&s_init_mux);
    if (ready) return ESP_OK;

    QueueHandle_t q = xQueueCreate(WEB_ASYNC_QUEUE_DEPTH, sizeof(web_async_job_t *));
    if (!q) {
        ESP_LOGE(TAG, "Failed to create async web queue");
        return ESP_ERR_NO_MEM;
    }

    /* The worker receives its queue handle as a task argument: it must not
     * read s_queue before the task has started (a boot-time race would pass
     * NULL to xQueueReceive and trip its assert). */
    TaskHandle_t task = psram_task_spawn(async_worker_task, "web_async",
                                        WEB_ASYNC_TASK_STACK, q, 3, 0);
    if (!task) {
        vQueueDelete(q);
        ESP_LOGE(TAG, "Failed to spawn async web worker");
        return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_init_mux);
    s_queue = q;
    s_task = task;
    portEXIT_CRITICAL(&s_init_mux);
    return ESP_OK;
}

esp_err_t web_async_submit(httpd_req_t *req, web_async_fn_t fn,
                           void *ctx, size_t ctx_size)
{
    if (!req || !fn) {
        if (ctx) {
            memset(ctx, 0, ctx_size);
            heap_caps_free(ctx);
        }
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_queue || !s_task) {
        if (web_async_init() != ESP_OK) {
            if (ctx) {
                memset(ctx, 0, ctx_size);
                heap_caps_free(ctx);
            }
            return ESP_ERR_INVALID_STATE;
        }
    }

    httpd_req_t *copy = NULL;
    esp_err_t err = httpd_req_async_handler_begin(req, &copy);
    if (err != ESP_OK) {
        if (ctx) {
            memset(ctx, 0, ctx_size);
            heap_caps_free(ctx);
        }
        return err;
    }

    web_async_job_t *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM);
    if (!job) {
        httpd_req_async_handler_complete(copy);
        if (ctx) {
            memset(ctx, 0, ctx_size);
            heap_caps_free(ctx);
        }
        return ESP_ERR_NO_MEM;
    }
    job->req = copy;
    job->fn = fn;
    job->ctx = ctx;
    job->ctx_size = ctx_size;

    if (xQueueSend(s_queue, &job, 0) != pdTRUE) {
        heap_caps_free(job);
        httpd_req_async_handler_complete(copy);
        if (ctx) {
            memset(ctx, 0, ctx_size);
            heap_caps_free(ctx);
        }
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t web_async_send_busy(httpd_req_t *req)
{
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_send(req,
                    "{\"error\":\"Device busy handling another request, try again\"}",
                    HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}
