#pragma once

/**
 * @file web_async.h
 * @brief Offload blocking outbound HTTP/TLS work from the single httpd worker.
 *
 * ESP-IDF's http server runs all URI handlers on one task. Any handler that
 * performs an outbound fetch inline stalls every other admin/API request for
 * the duration of that fetch, and forces the httpd task to reserve a large
 * internal-RAM stack for mbedTLS. This module takes an async copy of the
 * request and runs the work on a dedicated PSRAM-stack worker; the httpd task
 * returns immediately and stays responsive.
 *
 * Ownership: web_async_submit() always takes ownership of @p ctx (allocated in
 * PSRAM by the caller) and zeroes + frees it after the job finishes or if
 * submitting fails. The handler only needs to send an error response on a
 * non-OK return.
 */

#include <stddef.h>
#include "esp_err.h"
#include "esp_http_server.h"

typedef void (*web_async_fn_t)(httpd_req_t *req, void *ctx);

/** Create the worker queue and task. Idempotent; called by start_web_server(). */
esp_err_t web_async_init(void);

/**
 * Take an async copy of @p req and queue @p fn(req, ctx) on the worker task.
 * @param req      live httpd request (only valid during this handler call)
 * @param fn       work function; must send the full response on @p req
 * @param ctx      PSRAM context (ownership transferred; zeroed and freed)
 * @param ctx_size byte size of @p ctx for secret scrubbing before free
 */
esp_err_t web_async_submit(httpd_req_t *req, web_async_fn_t fn,
                           void *ctx, size_t ctx_size);

/** Return 503 JSON for a request whose async job could not be queued. */
esp_err_t web_async_send_busy(httpd_req_t *req);
