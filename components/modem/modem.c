#include "modem.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

typedef enum {
    BOUNDARY_CLEAR,
    BOUNDARY_FINAL,
    BOUNDARY_PROMPT,
    BOUNDARY_EDITOR,
} boundary_t;

// The application serializes access to each UART through its sole owner.
static boundary_t reconnect_boundary[UART_NUM_MAX];
static bool session_seen[UART_NUM_MAX];

struct modem {
    modem_config_t config;
    QueueHandle_t events;
    char line[MODEM_LINE_CAPACITY];
    char pending_command[MODEM_COMMAND_CAPACITY];
    char pending_prefix[MODEM_LINE_CAPACITY];
    size_t line_length;
    bool discard_line;
    bool waiting_for_final;
    bool awaiting_sms_prompt;
    bool ready_session;
    bool reconnecting;
    boundary_t boundary;
    bool uart_fault;
    bool watch_restart;
};

typedef struct {
    char *response;
    size_t capacity;
    size_t used;
    bool incomplete;
    bool ignore_final_before_payload;
    bool waiting_for_prompt;
    bool prompt_seen;
    modem_result_t *result;
} transaction_t;

static modem_final_t final_code(const char *line)
{
    if (strcmp(line, "OK") == 0) {
        return MODEM_FINAL_OK;
    }
    if (strcmp(line, "ERROR") == 0 || strncmp(line, "+CME ERROR:", 11) == 0 ||
        strncmp(line, "+CMS ERROR:", 11) == 0) {
        return MODEM_FINAL_ERROR;
    }
    return MODEM_FINAL_NONE;
}

static void handle_line(modem_t *modem, transaction_t *transaction)
{
    const char *line = modem->line + strspn(modem->line, " \t");
    bool rebooted = !strcmp(line, "RDY");
    modem_final_t final = final_code(line);
    if (modem->boundary != BOUNDARY_CLEAR) {
        // During quarantine no new command is outstanding. A final closes the
        // previous operation, or RDY proves the modem discarded it on reboot.
        if (rebooted || (modem->boundary == BOUNDARY_FINAL && final != MODEM_FINAL_NONE) ||
            ((modem->boundary == BOUNDARY_PROMPT || modem->boundary == BOUNDARY_EDITOR) &&
             final == MODEM_FINAL_ERROR)) {
            modem->boundary = BOUNDARY_CLEAR;
        }
        return;
    }
    if ((modem->watch_restart || (modem->ready_session && modem->waiting_for_final)) &&
        (rebooted || !strcmp(line, "NORMAL POWER DOWN") || !strcmp(line, "POWER DOWN"))) {
        ESP_LOGW("modem", "SIM7600 reboot or shutdown detected");
        if (rebooted) {
            modem->waiting_for_final = false;
        }
        modem->uart_fault = true;
        return;
    }
    if (final != MODEM_FINAL_NONE) {
        if (modem->waiting_for_final && modem->awaiting_sms_prompt && final == MODEM_FINAL_OK) {
            return;
        }
        if (transaction && transaction->ignore_final_before_payload && !transaction->used) {
            return;
        }
        if (modem->waiting_for_final && transaction) {
            transaction->result->final = final;
            strcpy(transaction->result->final_line, line);
        }
        modem->waiting_for_final = false;
        modem->awaiting_sms_prompt = false;
        return;
    }

    if (modem->waiting_for_final) {
        if (strcmp(line, modem->pending_command) == 0) {
            return;
        }
        bool serial_number = !strcmp(modem->pending_command, "AT+CGSN") &&
                             strlen(line) == 15 && strspn(line, "0123456789") == 15;
        if (serial_number || (modem->pending_prefix[0] &&
            strncmp(line, modem->pending_prefix, strlen(modem->pending_prefix)) == 0)) {
            size_t length = strlen(line);
            if (transaction && transaction->response && !transaction->incomplete) {
                if (length + 2 > transaction->capacity - transaction->used) {
                    transaction->incomplete = true;
                    return;
                }
                char *destination = transaction->response + transaction->used;
                memcpy(destination, line, length);
                destination[length] = '\n';
                destination[length + 1] = '\0';
                transaction->used += length + 1;
            }
            return;
        }
    }

    if (!modem->reconnecting && modem->config.on_notification) {
        modem->config.on_notification(line, modem->config.context);
    }
}

static void consume_byte(modem_t *modem, uint8_t byte, transaction_t *transaction)
{
    if (!modem->discard_line && modem->line_length == 1 && modem->line[0] == '>' && byte == ' ') {
        if (modem->boundary == BOUNDARY_PROMPT) {
            modem->line_length = 0;
            modem->boundary = BOUNDARY_EDITOR;
            return;
        }
        if (modem->awaiting_sms_prompt && modem->waiting_for_final) {
            modem->line_length = 0;
            modem->awaiting_sms_prompt = false;
            if (transaction && transaction->waiting_for_prompt) {
                transaction->prompt_seen = true;
            } else {
                modem->boundary = BOUNDARY_EDITOR;
                modem->waiting_for_final = false;
            }
            return;
        }
    }
    if (byte == '\r' || byte == '\n') {
        if (!modem->discard_line && modem->line_length > 0) {
            size_t end = modem->line_length;
            while (end && (modem->line[end - 1] == ' ' || modem->line[end - 1] == '\t')) {
                --end;
            }
            modem->line[end] = '\0';
            if (end) {
                handle_line(modem, transaction);
            }
        }
        modem->line_length = 0;
        modem->discard_line = false;
        return;
    }
    if (modem->discard_line) {
        return;
    }
    if (byte == 0 || modem->line_length == sizeof(modem->line) - 1) {
        modem->discard_line = true;
        if (transaction && modem->waiting_for_final) {
            transaction->incomplete = true;
        }
        return;
    }
    modem->line[modem->line_length++] = (char)byte;
}

static bool uart_healthy(modem_t *modem)
{
    uart_event_t event;
    while (xQueueReceive(modem->events, &event, 0) == pdTRUE) {
        if (event.type == UART_FIFO_OVF || event.type == UART_BUFFER_FULL ||
            event.type == UART_FRAME_ERR || event.type == UART_PARITY_ERR ||
            event.type == UART_BREAK) {
            if (!modem->uart_fault) {
                ESP_LOGE("modem", "UART%d receive fault (event %d)",
                         modem->config.port, event.type);
            }
            modem->uart_fault = true;
        }
    }
    return !modem->uart_fault;
}

static esp_err_t receive(modem_t *modem, transaction_t *transaction, uint32_t duration_ms)
{
    int64_t deadline = esp_timer_get_time() + (int64_t)duration_ms * 1000;
    do {
        if (!uart_healthy(modem)) {
            return ESP_FAIL;
        }
        uint8_t byte;
        int count = uart_read_bytes(modem->config.port, &byte, 1, 1);
        if (count < 0 || !uart_healthy(modem)) {
            modem->uart_fault = true;
            return ESP_FAIL;
        }
        if (count == 1) {
            if (transaction && esp_timer_get_time() >= deadline) {
                consume_byte(modem, byte, NULL);
                return ESP_ERR_TIMEOUT;
            }
            consume_byte(modem, byte, transaction);
            if (modem->uart_fault) {
                return ESP_FAIL;
            }
            if (transaction && transaction->prompt_seen) {
                return ESP_OK;
            }
            if (transaction && transaction->result->final != MODEM_FINAL_NONE) {
                return transaction->incomplete ? ESP_ERR_INVALID_SIZE : ESP_OK;
            }
        }
    } while (esp_timer_get_time() < deadline);

    return transaction ? ESP_ERR_TIMEOUT : ESP_OK;
}

esp_err_t modem_open(const modem_config_t *config, modem_t **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!config || config->baud_rate <= 0 || config->port >= UART_NUM_MAX ||
        config->port < 0 || config->tx_pin < 0 || config->rx_pin < 0 ||
        config->tx_pin == config->rx_pin) {
        return ESP_ERR_INVALID_ARG;
    }

    modem_t *modem = calloc(1, sizeof(*modem));
    if (!modem) {
        return ESP_ERR_NO_MEM;
    }
    modem->config = *config;
    uart_config_t uart = {
        .baud_rate = config->baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    if (uart_is_driver_installed(config->port)) {
        free(modem);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t error = uart_param_config(config->port, &uart);
    if (error == ESP_OK) {
        error = uart_set_pin(config->port, config->tx_pin, config->rx_pin,
                             UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (error == ESP_OK) {
        error = uart_driver_install(config->port, 2048, 0, 32, &modem->events, 0);
    }
    if (error != ESP_OK) {
        free(modem);
        return error;
    }
    modem->boundary = reconnect_boundary[config->port];
    modem->ready_session = session_seen[config->port];
    modem->reconnecting = modem->boundary != BOUNDARY_CLEAR;
    *out = modem;
    return ESP_OK;
}

void modem_close(modem_t *modem)
{
    if (modem) {
        boundary_t boundary = modem->boundary;
        if (boundary == BOUNDARY_CLEAR && modem->waiting_for_final && modem->ready_session) {
            boundary = modem->awaiting_sms_prompt ? BOUNDARY_PROMPT : BOUNDARY_FINAL;
        }
        reconnect_boundary[modem->config.port] = boundary;
        session_seen[modem->config.port] = modem->ready_session;
        uart_driver_delete(modem->config.port);
        free(modem);
    }
}

void modem_watch_restart(modem_t *modem)
{
    modem->ready_session = true;
    modem->watch_restart = true;
}

esp_err_t modem_poll(modem_t *modem, uint32_t duration_ms)
{
    if (!modem || duration_ms == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    return receive(modem, NULL, duration_ms);
}

bool modem_reconnect_pending(const modem_t *modem)
{
    return modem && !modem->uart_fault && modem->boundary != BOUNDARY_CLEAR;
}

bool modem_maintenance_ready(modem_t *modem)
{
    return modem && receive(modem, NULL, 20) == ESP_OK &&
           modem->boundary == BOUNDARY_CLEAR && !modem->waiting_for_final && !modem->line_length && !modem->discard_line;
}

static esp_err_t run_command(modem_t *modem, const char *command, const char *response_prefix,
                             uint32_t timeout_ms, char *response, size_t response_size,
                             modem_result_t *result, const char *pdu, bool ignore_final_before_payload,
                             modem_sms_claim_fn claim, void *claim_context)
{
    if (!modem || !command || !result || timeout_ms == 0 ||
        (response_prefix && (!*response_prefix ||
         strnlen(response_prefix, MODEM_LINE_CAPACITY) == MODEM_LINE_CAPACITY)) || ((response == NULL) != (response_size == 0))) {
        return ESP_ERR_INVALID_ARG;
    }
    *result = (modem_result_t){0};
    if (response) {
        response[0] = '\0';
    }

    char wire[MODEM_COMMAND_CAPACITY];
    size_t length = strnlen(command, sizeof(wire));
    if (length < 2 || length >= sizeof(wire) || strncmp(command, "AT", 2) != 0 ||
        strpbrk(command, "\r\n")) {
        return ESP_ERR_INVALID_ARG;
    }

    // Service already-buffered input before attributing any line to this command.
    esp_err_t error = receive(modem, NULL, 20);
    if (error != ESP_OK) {
        return error;
    }
    if (modem->boundary != BOUNDARY_CLEAR || modem->waiting_for_final || modem->line_length || modem->discard_line) {
        return ESP_ERR_INVALID_STATE;
    }

    transaction_t transaction = {
        .response = response,
        .capacity = response_size,
        .result = result,
        .waiting_for_prompt = pdu != NULL,
        .ignore_final_before_payload = ignore_final_before_payload,
    };
    strcpy(modem->pending_command, command);
    strcpy(modem->pending_prefix, response_prefix ? response_prefix : "");
    memcpy(wire, command, length);
    wire[length] = '\r';
    modem->waiting_for_final = true;
    modem->awaiting_sms_prompt = pdu != NULL;
    if (uart_write_bytes(modem->config.port, wire, length + 1) != (int)(length + 1)) {
        modem->uart_fault = true;
        return ESP_FAIL;
    }
    error = receive(modem, &transaction, pdu ? 5000 : timeout_ms);
    if (!pdu) {
        return error;
    }
    if (!transaction.prompt_seen) {
        if (error == ESP_ERR_TIMEOUT) {
            // The modem may enter its input editor after this deadline. Require
            // reinitialization before allowing any more AT commands.
            modem->uart_fault = true;
        }
        return error == ESP_OK ? ESP_ERR_INVALID_RESPONSE : error;
    }

    if (claim) {
        esp_err_t claimed = claim(claim_context);
        if (claimed != ESP_OK) {
            const char escape = 0x1b;
            transaction.waiting_for_prompt = false;
            transaction.prompt_seen = false;
            if (uart_write_bytes(modem->config.port, &escape, 1) != 1 ||
                receive(modem, &transaction, 5000) != ESP_OK) {
                modem->uart_fault = true;
            }
            return claimed;
        }
    }

    char payload[MODEM_LINE_CAPACITY];
    size_t payload_length = strlen(pdu);
    memcpy(payload, pdu, payload_length);
    payload[payload_length] = 0x1a;
    if (uart_write_bytes(modem->config.port, payload, payload_length + 1) !=
        (int)(payload_length + 1)) {
        modem->uart_fault = true;
        return ESP_FAIL;
    }
    transaction.waiting_for_prompt = false;
    transaction.prompt_seen = false;
    error = receive(modem, &transaction, timeout_ms);
    if (error == ESP_OK &&
        (result->final != MODEM_FINAL_OK || strncmp(response, "+CMGS:", 6) != 0)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return error;
}

esp_err_t modem_command(modem_t *modem, const char *command, const char *response_prefix,
                        uint32_t timeout_ms, char *response, size_t response_size,
                        modem_result_t *result)
{
    return run_command(modem, command, response_prefix, timeout_ms, response,
                       response_size, result, NULL, false, NULL, NULL);
}

// Only startup may abandon a read-only probe. Normal AT commands keep the
// pending transaction guard until their final arrives.
static void retire_startup_probe(modem_t *modem)
{
    modem->waiting_for_final = false;
    modem->line_length = 0;
    modem->discard_line = false;
    modem->pending_command[0] = '\0';
    modem->pending_prefix[0] = '\0';
}

static bool startup_probe(modem_t *modem, const char *command, const char *prefix,
                          char max_value, bool retry)
{
    char response[24];
    modem_result_t result;
    if (run_command(modem, command, prefix, 2000, response, sizeof(response),
                    &result, NULL, retry, NULL, NULL) != ESP_OK || result.final != MODEM_FINAL_OK ||
        !response[0]) {
        return false;
    }
    const char *value = response + strlen(prefix);
    value += strspn(value, " \t");
    return *value >= '0' && *value <= max_value && !strcmp(value + 1, "\n");
}

static bool command_mode_confirmed(modem_t *modem, bool *ambiguous)
{
    if (startup_probe(modem, "AT+CMGF?", "+CMGF:", '1', false)) {
        return true;
    }
    if (receive(modem, NULL, 750) != ESP_OK) {
        return false;
    }
    bool retired = modem->waiting_for_final;
    if (retired && modem->ready_session) {
        // Recovery cannot retire a probe: its final would be indistinguishable
        // from a response to the next command on this known AT stream.
        *ambiguous = true;
        return false;
    }
    retire_startup_probe(modem);

    if (startup_probe(modem, "AT+CMEE?", "+CMEE:", '2', retired)) {
        if (!retired) {
            return true;
        }
        // The retry's OK could belong to the retired probe. Require another
        // distinct solicited response and final to corroborate AT readiness.
        *ambiguous = true;
        if (startup_probe(modem, "AT+CFUN?", "+CFUN:", '9', true)) {
            return true;
        }
    }

    if (receive(modem, NULL, 750) == ESP_OK) {
        *ambiguous |= retired || modem->waiting_for_final;
        if (!*ambiguous) {
            retire_startup_probe(modem);
        }
    }
    return false;
}

static esp_err_t sync_startup(modem_t *modem)
{
    bool ambiguous = false;
    if (command_mode_confirmed(modem, &ambiguous)) {
        return ESP_OK;
    }
    if (modem->uart_fault) {
        return ESP_FAIL;
    }

    if (ambiguous) {
        // Neither a flush nor a guard interval can label a future bare OK.
        ESP_LOGE("modem", "Startup AT response ambiguous; skipping PPP escape and hangup");
        return ESP_ERR_INVALID_STATE;
    }

    // Startup has no live transactions to preserve. A previous ESP32 boot
    // may have left the powered modem in PPP while our UART parser timed out.
    // SIM7600 requires a quiet TX guard interval on each side of bare +++.
    uart_port_t port = modem->config.port;
    if (uart_wait_tx_done(port, pdMS_TO_TICKS(200)) != ESP_OK) {
        return ESP_FAIL;
    }
    vTaskDelay(pdMS_TO_TICKS(1200));
    // Drain queued input before the escape without treating an RX flush
    // as evidence that all responses have arrived.
    if (receive(modem, NULL, 20) != ESP_OK || modem->line_length || modem->discard_line) {
        return ESP_ERR_INVALID_STATE;
    }
    modem->ready_session = true;
    modem->waiting_for_final = true;
    if (uart_write_bytes(port, "+++", 3) != 3 ||
        uart_wait_tx_done(port, pdMS_TO_TICKS(200)) != ESP_OK) {
        modem->uart_fault = true;
        return ESP_FAIL;
    }
    vTaskDelay(pdMS_TO_TICKS(1200));

    modem_result_t result = {0};
    transaction_t escape = {.result = &result};
    if (receive(modem, &escape, 2000) != ESP_OK || result.final != MODEM_FINAL_OK ||
        !command_mode_confirmed(modem, &ambiguous) || ambiguous) {
        return ESP_ERR_INVALID_STATE;
    }

    // Escape preserves the original data call. End it only after the
    // acknowledged escape and a solicited command-mode payload.
    if (modem_command(modem, "ATH", NULL, 10000, NULL, 0, &result) != ESP_OK ||
        result.final != MODEM_FINAL_OK || !command_mode_confirmed(modem, &ambiguous)) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGI("modem", "Recovered command mode and ended stale data call");
    return ESP_OK;
}

static esp_err_t finish_boundary(modem_t *modem)
{
    esp_err_t error = receive(modem, NULL, 1000);
    if (error != ESP_OK) {
        return error;
    }
    if (modem->boundary == BOUNDARY_EDITOR) {
        // A late prompt opens the old editor. Abort it without sending a TPDU.
        const char escape = 0x1b;
        modem->boundary = BOUNDARY_FINAL;
        if (uart_write_bytes(modem->config.port, &escape, 1) != 1) {
            modem->uart_fault = true;
            return ESP_FAIL;
        }
        error = receive(modem, NULL, 1000);
    }
    return error != ESP_OK ? error :
           modem->boundary == BOUNDARY_CLEAR ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t modem_sync_startup(modem_t *modem)
{
    if (!modem) {
        return ESP_ERR_INVALID_ARG;
    }
    if (modem->waiting_for_final) {
        return ESP_ERR_INVALID_STATE;
    }
    // Do not deliver PPP fragments or stale notifications during recovery.
    modem_notification_fn notify = modem->config.on_notification;
    modem->config.on_notification = NULL;
    esp_err_t error = ESP_OK;
    if (modem->boundary != BOUNDARY_CLEAR) {
        error = finish_boundary(modem);
    }
    if (error == ESP_OK) {
        error = sync_startup(modem);
    }
    modem->config.on_notification = notify;
    if (error == ESP_OK) {
        modem->reconnecting = false;
    } else if (modem->ready_session && modem->waiting_for_final) {
        // Keep the same quarantine on this handle and on any later reopen.
        modem->boundary = BOUNDARY_FINAL;
        modem->waiting_for_final = false;
        modem->reconnecting = true;
    }
    return error;
}

esp_err_t modem_submit_sms_claimed(modem_t *modem, unsigned tpdu_length, const char *pdu,
                                  modem_result_t *result, modem_sms_claim_fn claim, void *context)
{
    if (!pdu || !tpdu_length || tpdu_length > 176) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t length = strnlen(pdu, MODEM_LINE_CAPACITY);
    if (length != 2 * (tpdu_length + 1) || strspn(pdu, "0123456789ABCDEFabcdef") != length ||
        pdu[0] != '0' || pdu[1] != '0') {
        return ESP_ERR_INVALID_ARG;
    }

    char command[24];
    char response[MODEM_LINE_CAPACITY];
    snprintf(command, sizeof(command), "AT+CMGS=%u", tpdu_length);
    return run_command(modem, command, "+CMGS:", 60000, response, sizeof(response), result, pdu, false, claim, context);
}


esp_err_t modem_submit_sms(modem_t *modem, unsigned tpdu_length, const char *pdu,
                           modem_result_t *result)
{
    return modem_submit_sms_claimed(modem, tpdu_length, pdu, result, NULL, NULL);
}
