/*
 * mgnetwork.c
 *
 *  Created on: 15 Jun 2026
 *      Author: gardn
 */
#include "mgnetwork.h"
#include "storage.h"
#include "esp_err.h"
#include "bw_settings.h"
#include "driver/uart.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include <fcntl.h>

static const char *MGNW_TAG = "MG_NW";
extern esp_modem_dce_t *dce;
extern SemaphoreHandle_t connection_sema; 
extern rep_state reporting_state;
extern esp_netif_t * esp_netif;

/*  Every AT command goes through these two. esp_modem copies each reply into the
 *  caller's buffer assuming it holds CONFIG_ESP_MODEM_C_API_STR_MAX bytes (raised
 *  to 1024 for the neighbour cell list), so the reply lands in a buffer of that
 *  size first and is then copied into the caller's, cut to fit.                  */
static esp_err_t modem_at_common(const char *cmd, char *out, size_t size, const char *pass,
                                 const char *fail, int timeout_ms)
{
    if (out == NULL || size == 0) {
        return pass ? esp_modem_at_raw(dce, cmd, NULL, pass, fail, timeout_ms)
                    : esp_modem_at(dce, cmd, NULL, timeout_ms);
    }
    char *reply = calloc(1, CONFIG_ESP_MODEM_C_API_STR_MAX);
    if (reply == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = pass ? esp_modem_at_raw(dce, cmd, reply, pass, fail, timeout_ms)
                         : esp_modem_at(dce, cmd, reply, timeout_ms);
    strlcpy(out, reply, size);
    free(reply);
    return err;
}

/*  A normal command: the reply's last line (esp_modem keeps only that)  */
static esp_err_t modem_at(const char *cmd, char *out, size_t size, int timeout_ms)
{
    return modem_at_common(cmd, out, size, NULL, NULL, timeout_ms);
}

/*  The whole reply, every line, up to "OK" or "ERROR"  */
static esp_err_t modem_at_all_lines(const char *cmd, char *out, size_t size, int timeout_ms)
{
    char line[64];
    snprintf(line, sizeof(line), "%s\r", cmd);      /*  The raw call does not add the CR  */
    return modem_at_common(line, out, size, "OK", "ERROR", timeout_ms);
}

static esp_err_t log_modem_status(const char *command)
{
    char response[256] = {0};
    esp_err_t err = modem_at(command, response, sizeof(response), 3000);
    if (err == ESP_OK) {
        ESP_LOGI(MGNW_TAG, "%s: %s", command, response);
    } else {
        ESP_LOGW(MGNW_TAG, "%s failed: %s", command, esp_err_to_name(err));
    }
    return err;
}


/*  Workflow and lifecycle for clip sampling and PPP network connections
 *  1. Initialise the system
 *  2. Initialise the uart and serial dte 
 *  3. Initialise the modem
 *  4. Enter the state-handler Loop:
 *      Start in idle mode
 *      Check time and if active time enter sampling mode
 *      If sample matches rules:
 *          Capture a 5 second clip      
 *          Power on the modem
 *          Create a TCP socket and request PPP mode
 *          Wait in the state handler for the PPP IP event
 *          Send and archive each pending clip
 *          On completeion of the send:
 *          Break out of PPP mode back to command mode 
 *          Power down the modem
 *          Enter the idle state re-start at line 20
 * 
 */ 



static bw_network_info_t s_network = {.csq = 99};

const bw_network_info_t *network_info(void)
{
    return &s_network;
}

/*  Copies the index'th (from 0) double-quoted string in s to out; false if absent  */
static bool quoted_field(const char *s, int index, char *out, size_t size)
{
    for (int i = 0; s != NULL; i++) {
        const char *open = strchr(s, '"');
        const char *close = open ? strchr(open + 1, '"') : NULL;
        if (close == NULL) {
            return false;
        }
        if (i == index) {
            size_t len = (size_t) (close - open - 1);
            if (len >= size) {
                len = size - 1;
            }
            memcpy(out, open + 1, len);
            out[len] = '\0';
            return true;
        }
        s = close + 1;
    }
    return false;
}

/*  Splits a "+QENG: ..." line at its commas, dropping quotes, into at most max fields
 *  (pointers into buf, which is changed). Returns the number of fields.            */
static int split_fields(char *buf, char *fields[], int max)
{
    char *p = strchr(buf, ':');
    p = p ? p + 1 : buf;
    int n = 0;
    while (n < max) {
        while (*p == ' ') {
            p++;
        }
        char *end = strchr(p, ',');
        if (end != NULL) {
            *end = '\0';
        }
        size_t len = strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == '\n' || p[len - 1] == ' ')) {
            p[--len] = '\0';
        }
        if (len >= 2 && p[0] == '"' && p[len - 1] == '"') {
            p[len - 1] = '\0';
            p++;
        }
        fields[n++] = p;
        if (end == NULL) {
            break;
        }
        p = end + 1;
    }
    return n;
}

/*  AT+QENG="servingcell" on this EG915 (LTE), confirmed 2026-11-13:
 *  +QENG: "servingcell","NOCONN","LTE","FDD",234,30,80D701,359,1617,3,5,5,6627,-82,-5,-57,12,44
 *          0             1        2     3     4   5  6      7   8    9 10 11 12  13  14 15  16 17
 *  state, technology, duplex, MCC, MNC, cell id (hex), physical cell id, EARFCN, band,
 *  UL and DL bandwidth, TAC (hex), RSRP, RSRQ, RSSI, SINR, then one more (srxlev?).  */
static void read_serving_cell(void)
{
    char reply[256] = {0};
    esp_err_t err = modem_at("AT+QENG=\"servingcell\"", reply, sizeof(reply), 3000);
    if (err != ESP_OK) {
        ESP_LOGW(MGNW_TAG, "AT+QENG=\"servingcell\" failed: %s", esp_err_to_name(err));
        snprintf(s_network.serving_cell, sizeof(s_network.serving_cell), "failed: %s", esp_err_to_name(err));
        return;
    }
    for (char *c = reply; *c; c++) {
        if (*c == '\r' || *c == '\n') {
            *c = ' ';
        }
    }
    strlcpy(s_network.serving_cell, reply, sizeof(s_network.serving_cell));
    ESP_LOGI(MGNW_TAG, "Serving cell: %s", reply);

    char *f[20];
    int n = split_fields(reply, f, 20);
    bw_cell_t *c = &s_network.cell;
    if (n >= 17 && strcmp(f[0], "servingcell") == 0 && strcmp(f[2], "LTE") == 0) {
        c->mcc = atoi(f[4]);
        c->mnc = atoi(f[5]);
        c->cell_id = strtoul(f[6], NULL, 16);
        c->pci = atoi(f[7]);
        c->earfcn = atoi(f[8]);
        c->band = atoi(f[9]);
        c->tac = strtoul(f[12], NULL, 16);
        c->rsrp = atoi(f[13]);
        c->rsrq = atoi(f[14]);
        c->rssi = atoi(f[15]);
        c->sinr = atoi(f[16]);
        c->valid = true;
        ESP_LOGI(MGNW_TAG, "Cell %lX (mast %lu, sector %lu), TAC %lX, band %d, RSRP %d dBm, SINR %d dB",
                 (unsigned long) c->cell_id, (unsigned long) (c->cell_id >> 8), (unsigned long) (c->cell_id & 0xff),
                 (unsigned long) c->tac, c->band, c->rsrp, c->sinr);
    } else {
        ESP_LOGW(MGNW_TAG, "Serving cell reply not in the expected LTE format; kept raw only");
    }
}

/*  TRIAL: AT+QENG="neighbourcell", one "+QENG:" line per cell heard, kept raw (one
 *  per line) until the format of this EG915's reply is confirmed  */
static void read_neighbour_cells(void)
{
    char *reply = calloc(1, CONFIG_ESP_MODEM_C_API_STR_MAX);
    if (reply == NULL) {
        return;
    }
    esp_err_t err = modem_at_all_lines("AT+QENG=\"neighbourcell\"", reply, CONFIG_ESP_MODEM_C_API_STR_MAX, 3000);
    if (err != ESP_OK) {
        ESP_LOGW(MGNW_TAG, "AT+QENG=\"neighbourcell\" failed: %s", esp_err_to_name(err));
        snprintf(s_network.neighbours, sizeof(s_network.neighbours), "failed: %s\n", esp_err_to_name(err));
        free(reply);
        return;
    }
    /*  Keep only the "+QENG:" lines, each ending in '\n'  */
    size_t used = 0;
    char *save = NULL;
    for (char *line = strtok_r(reply, "\r\n", &save); line != NULL; line = strtok_r(NULL, "\r\n", &save)) {
        if (strncmp(line, "+QENG:", 6) != 0) {
            continue;
        }
        ESP_LOGI(MGNW_TAG, "Neighbour cell: %s", line);
        int w = snprintf(s_network.neighbours + used, sizeof(s_network.neighbours) - used, "%s\n", line);
        if (w < 0 || (size_t) w >= sizeof(s_network.neighbours) - used) {
            ESP_LOGW(MGNW_TAG, "Neighbour cell list cut short");
            break;
        }
        used += (size_t) w;
        s_network.neighbour_count++;
    }
    ESP_LOGI(MGNW_TAG, "%d neighbour cell(s) heard", s_network.neighbour_count);
    free(reply);
}

/*  Asks the modem which network it registered on, and how strong the signal is.
 *  Must run in command mode, before PPP starts. Failures only leave fields empty.  */
static void read_network_info(void)
{
    char response[160];

    memset(response, 0, sizeof(response));
    if (modem_at("AT+COPS?", response, sizeof(response), 3000) == ESP_OK) {
        /*  +COPS: 0,0,"EE",7  */
        quoted_field(strstr(response, "+COPS:"), 0, s_network.operator_name, sizeof(s_network.operator_name));
    }

    memset(response, 0, sizeof(response));
    if (modem_at("AT+QNWINFO", response, sizeof(response), 3000) == ESP_OK) {
        /*  +QNWINFO: "FDD LTE","23430","LTE BAND 3",1617  */
        const char *info = strstr(response, "+QNWINFO:");
        char act[16] = "", band[24] = "";
        quoted_field(info, 0, act, sizeof(act));
        quoted_field(info, 1, s_network.network_code, sizeof(s_network.network_code));
        quoted_field(info, 2, band, sizeof(band));
        int band_no;
        const char *b = strstr(band, "BAND ");
        if (b != NULL && sscanf(b, "BAND %d", &band_no) == 1) {
            snprintf(s_network.radio, sizeof(s_network.radio), "%.15s B%d", act, band_no);
        } else {
            snprintf(s_network.radio, sizeof(s_network.radio), "%.15s %.12s", act, band);
        }
    }

    memset(response, 0, sizeof(response));
    int rssi, ber;
    const char *csq;
    if (modem_at("AT+CSQ", response, sizeof(response), 3000) == ESP_OK &&
        (csq = strstr(response, "+CSQ:")) != NULL && sscanf(csq, "+CSQ: %d,%d", &rssi, &ber) == 2) {
        s_network.csq = rssi;
    }

    read_serving_cell();
    read_neighbour_cells();

    if (s_network.csq >= 0 && s_network.csq <= 31) {
        ESP_LOGI(MGNW_TAG, "Network: %s (%s), %s, signal %d/31 (%d dBm)",
                 s_network.operator_name[0] ? s_network.operator_name : "?",
                 s_network.network_code[0] ? s_network.network_code : "?",
                 s_network.radio[0] ? s_network.radio : "?", s_network.csq, -113 + 2 * s_network.csq);
    } else {
        ESP_LOGI(MGNW_TAG, "Network: %s (%s), %s, signal unknown",
                 s_network.operator_name[0] ? s_network.operator_name : "?",
                 s_network.network_code[0] ? s_network.network_code : "?",
                 s_network.radio[0] ? s_network.radio : "?");
    }
}

esp_err_t wait_for_cellular_ready(void)
{
    /*  Forget the last connection's network, so a stale one is never reported  */
    memset(&s_network, 0, sizeof(s_network));
    s_network.csq = 99;

    esp_err_t err = modem_at("AT+CEREG=2", NULL, 0, 3000);
    if (err != ESP_OK) {
        ESP_LOGE(MGNW_TAG, "Failed to enable detailed registration reports: %s",
                 esp_err_to_name(err));
        return err;
    }

    log_modem_status("AT+CGDCONT?");

    const TickType_t registration_timeout = pdMS_TO_TICKS(120000);
    const TickType_t poll_interval = pdMS_TO_TICKS(5000);
    TickType_t start = xTaskGetTickCount();
    bool registered = false;
    battery_load_reset();

    while ((xTaskGetTickCount() - start) < registration_timeout) {
        char response[128] = {0};
        int reporting_mode;
        int registration_status;

        err = modem_at("AT+CEREG?", response, sizeof(response), 3000);
        char *registration = strstr(response, "+CEREG:");

        if (err == ESP_OK && registration != NULL &&
            sscanf(registration, "+CEREG: %d,%d",
                   &reporting_mode, &registration_status) == 2) {
            if (registration_status == 1 || registration_status == 5) {
                ESP_LOGI(MGNW_TAG, "Cellular registration successful (status %d)",
                         registration_status);
                registered = true;
                break;
            }

            ESP_LOGI(MGNW_TAG, "Waiting for cellular registration (status %d)",
                     registration_status);
        } else {
            ESP_LOGW(MGNW_TAG, "Could not parse AT+CEREG? response: %s", response);
        }

        /*  Registration is when the modem draws its current peaks; they are short,
         *  so sample the battery often through the wait and keep the lowest  */
        const TickType_t sample_interval = pdMS_TO_TICKS(100);
        for (TickType_t waited = 0; waited < poll_interval; waited += sample_interval) {
            battery_load_sample();
            vTaskDelay(sample_interval);
        }
    }

    if (battery_load_min_mv() > 0) {
        ESP_LOGI(MGNW_TAG, "Battery under modem load: lowest %d mV", battery_load_min_mv());
    }
    if (registered) {
        read_network_info();
    }

    if (!registered) {
        ESP_LOGE(MGNW_TAG, "Timed out waiting for cellular registration");
        err = log_modem_status("AT+CPIN?");
        if (err == ESP_OK) {
          err = log_modem_status("AT+CFUN?");
        }
        if (err == ESP_OK) {
            log_modem_status("AT+COPS?");
        }
        if (err == ESP_OK) {
            log_modem_status("AT+CEREG?");
        }
        if (err == ESP_OK) {
            log_modem_status("AT+CGATT?");
        }
        if (err == ESP_OK) {
            log_modem_status("AT+QNWINFO");
        }
        return ESP_ERR_TIMEOUT;
    }

    const TickType_t attachment_timeout = pdMS_TO_TICKS(60000);
    start = xTaskGetTickCount();

    while ((xTaskGetTickCount() - start) < attachment_timeout) {
        char response[128] = {0};
        int attached = 0;

        err = modem_at("AT+CGATT?", response, sizeof(response), 3000);
        char *attachment = strstr(response, "+CGATT:");

        if (err == ESP_OK && attachment != NULL &&
            sscanf(attachment, "+CGATT: %d", &attached) == 1) {
            if (attached == 1) {
                ESP_LOGI(MGNW_TAG, "Packet service attached");
                return ESP_OK;
            }

            ESP_LOGI(MGNW_TAG, "Waiting for packet-service attachment");
        } else {
            ESP_LOGW(MGNW_TAG, "Could not parse AT+CGATT? response: %s", response);
        }

        vTaskDelay(poll_interval);
    }

    ESP_LOGE(MGNW_TAG, "Timed out waiting for packet-service attachment");
    log_modem_status("AT+CGATT?");
    log_modem_status("AT+QNWINFO");
    return ESP_ERR_TIMEOUT;
}


/**
 * @brief Configures APN, IPv4 protocol, PAP authentication, and roaming on a Quectel EG915 modem.
 */
esp_err_t configure_quectel_eg915(esp_modem_dce_t *dce, esp_netif_t *esp_netif)
{
    if (dce == NULL || esp_netif == NULL) {
        ESP_LOGE(MGNW_TAG, "Invalid modem or netif handle");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err;

    // 1 & 2. Set APN to "eapn1.net" and IP Protocol to IPv4 ("IP") using CamelCase struct
    esp_modem_PdpContext_t pdp_ctx = {
        .apn = "eapn1.net",
        .protocol_type = "IP",  
        .context_id = 1
    };
    
    // Pass by reference using '&'
    err = esp_modem_set_pdp_context(dce, &pdp_ctx); 
    if (err != ESP_OK) {
        ESP_LOGE(MGNW_TAG, "Failed to set APN and IP Protocol: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(MGNW_TAG, "APN set to '%s' and protocol set to '%s' context ID = %d", pdp_ctx.apn, pdp_ctx.protocol_type, pdp_ctx.context_id);

    // 3. Set Authentication type to PAP on the PPP network interface
    err = esp_netif_ppp_set_auth(esp_netif, NETIF_PPP_AUTHTYPE_PAP, "", "");
    if (err != ESP_OK) {
        ESP_LOGE(MGNW_TAG, "Failed to set PAP authentication: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(MGNW_TAG, "Authentication type configured to PAP");

    // 4. Enable Roaming via Quectel-specific AT command configuration
    // Corrected to exactly 4 parameters: dce, command string, response buffer, timeout
    // Using NULL because we only care if the modem returns ESP_OK or a timeout/error
    err = modem_at("AT+QCFG=\"roamservice\",2", NULL, 0, 1000);
    if (err != ESP_OK) {
        ESP_LOGE(MGNW_TAG, "Failed to enable roaming via AT command: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(MGNW_TAG, "Roaming successfully enabled");

    return ESP_OK;
}





/**
 * Toggles the EG915 Power state.
 * Pulse duration of 1 second is standard for most EG915 carrier boards.
 */
void pulse_modem_power(void) {
    ESP_LOGI(MGNW_TAG, "Pulsing Modem PWRKEY on GPIO %d...", MODEM_PWRKEY_PIN);
    
    // Pull Low (via inverter)
    gpio_set_level(MODEM_PWRKEY_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(1000)); // 1 second pulse
    
    // Release High (via inverter)
    gpio_set_level(MODEM_PWRKEY_PIN, 0);
    
    // Wait for the modem to actually boot or shut down
    ESP_LOGI(MGNW_TAG, "Waiting for modem state transition...");
    vTaskDelay(pdMS_TO_TICKS(5000));
}

/**
 * Restarts a modem that is on, and should leave one that is off still off.
 * Unlike PWRKEY this is not a toggle, so it is safe when the power state is unknown.
 */
void pulse_modem_reset(void) {
    ESP_LOGI(MGNW_TAG, "Pulsing Modem RESET_N on GPIO %d...", MODEM_RESET_PIN);

    // Pull Low (via inverter)
    gpio_set_level(MODEM_RESET_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(BW_MODEM_RESET_PULSE_MS));

    // Release High (via inverter)
    gpio_set_level(MODEM_RESET_PIN, 0);
}

/*  The ESP32's side of the modem serial link. esp_modem opens the UART at the base
 *  rate each time the driver is created; the rate is changed only through these.  */
static const int s_baud_rates[] = BW_MODEM_BAUD_RATES;
static int s_uart_baud = BW_MODEM_BASE_BAUD;
static bool s_flow_on = false;               /*  RTS/CTS on at both ends this session (1.9.3)  */

static void set_uart_baud(int baud)
{
    if (uart_set_baudrate(MODEM_UART_PORT, (uint32_t) baud) == ESP_OK) {
        s_uart_baud = baud;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    uart_flush_input(MODEM_UART_PORT);
}

int modem_link_baud(void)
{
    return s_uart_baud;
}

void modem_link_diag(const char *when)
{
    size_t rx_waiting = 0;
    uart_get_buffered_data_len(MODEM_UART_PORT, &rx_waiting);
    bool tx_drained = uart_wait_tx_done(MODEM_UART_PORT, pdMS_TO_TICKS(50)) == ESP_OK;
    ESP_LOGW(MGNW_TAG, "Serial link %s: %d baud, flow control %s, CTS pin %d reads %d (0 = clear to send), "
             "ESP32 send %s, %u bytes received and not yet read",
             when, s_uart_baud, s_flow_on ? "on" : "off", MODEM_UART_CTS_PIN, gpio_get_level(MODEM_UART_CTS_PIN),
             tx_drained ? "empty" : "STUCK (data not leaving)", (unsigned) rx_waiting);
}

/*  AT sync at the current rate, then at each other rate the modem might be using (one
 *  left at a faster rate by a session that ended abnormally). Leaves the link at the
 *  rate that answered, or at the base rate if none did.                             */
static bool modem_sync_any_rate(void)
{
    if (esp_modem_sync(dce) == ESP_OK) {
        return true;
    }
    int tried = s_uart_baud;
    for (size_t i = 0; i < sizeof(s_baud_rates) / sizeof(s_baud_rates[0]); i++) {
        if (s_baud_rates[i] == tried) {
            continue;
        }
        set_uart_baud(s_baud_rates[i]);
        if (esp_modem_sync(dce) == ESP_OK) {
            ESP_LOGW(MGNW_TAG, "Modem answered at %d baud (not %d)", s_baud_rates[i], tried);
            return true;
        }
    }
    set_uart_baud(BW_MODEM_BASE_BAUD);
    return false;
}

/*  The modem answers OK to AT+IPR at the old rate and only then changes; it takes
 *  longer than 100 ms (seen on f30f34), and a command sent in that gap is lost. So
 *  after each change, AT until it answers at the new rate. Milliseconds taken, or -1.  */
#define BW_MODEM_BAUD_SETTLE_MS 3000
static int wait_for_link(void)
{
    int64_t start = esp_timer_get_time();
    while (esp_timer_get_time() - start < (int64_t) BW_MODEM_BAUD_SETTLE_MS * 1000) {
        vTaskDelay(pdMS_TO_TICKS(100));
        uart_flush_input(MODEM_UART_PORT);
        if (esp_modem_sync(dce) == ESP_OK) {
            return (int) ((esp_timer_get_time() - start) / 1000);
        }
    }
    return -1;
}

/*  Hardware flow control (1.9.3), for the session, when the modem_flow_control setting
 *  asks for it: the modem first (AT+IFC=2,2), then the ESP32's UART. Like AT+IPR, the
 *  EG915 answers OK and applies the change later (f30f34: the first version checked
 *  after 100 ms, read 0,0, gave up, and the modem then obeyed an RTS left at "stop"),
 *  so AT+IFC? is asked until it reads 2,2. If it never does, both ends go back to no
 *  flow control. The modem does not keep AT+IFC through a power-off (no AT&W is sent),
 *  so every session starts without it.                                                */
#define BW_MODEM_IFC_SETTLE_MS 3000

/*  With flow control off, RTS is held at "clear to send" rather than left floating
 *  (or at "stop", the UART's level when hardware control is turned off), so the modem
 *  can always send whatever its own AT+IFC setting.                                    */
static void set_esp32_flow(bool on)
{
    uart_set_pin(MODEM_UART_PORT, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE,
                 MODEM_UART_RTS_PIN, MODEM_UART_CTS_PIN);
    if (on) {
        uart_set_hw_flow_ctrl(MODEM_UART_PORT, UART_HW_FLOWCTRL_CTS_RTS,
                              UART_HW_FIFO_LEN(MODEM_UART_PORT) - 8);
    } else {
        uart_set_hw_flow_ctrl(MODEM_UART_PORT, UART_HW_FLOWCTRL_DISABLE, 0);
        uart_set_rts(MODEM_UART_PORT, 1);       /*  1 = RTS low = clear to send  */
    }
}

bool modem_flow_on(void)
{
    return s_flow_on;
}

/*  Asks AT+IFC? until the reply contains want, for up to BW_MODEM_IFC_SETTLE_MS.
 *  Milliseconds taken, or -1; the last reply is left in reply.                    */
static int wait_for_ifc(const char *want, char *reply, size_t size)
{
    int64_t start = esp_timer_get_time();
    while (esp_timer_get_time() - start < (int64_t) BW_MODEM_IFC_SETTLE_MS * 1000) {
        vTaskDelay(pdMS_TO_TICKS(200));
        reply[0] = '\0';
        if (modem_at("AT+IFC?", reply, size, 500) == ESP_OK && strstr(reply, want) != NULL) {
            return (int) ((esp_timer_get_time() - start) / 1000);
        }
    }
    return -1;
}

static void set_flow_control(bool want)
{
    if (!want) {
        return;                         /*  As every session starts: off at both ends  */
    }
    esp_err_t err = modem_at("AT+IFC=2,2", NULL, 0, 2000);
    if (err != ESP_OK) {
        ESP_LOGW(MGNW_TAG, "Modem refused AT+IFC=2,2 (%s); no flow control this session", esp_err_to_name(err));
        return;
    }
    set_esp32_flow(true);
    char reply[64] = {0};
    int settle_ms = wait_for_ifc("2,2", reply, sizeof(reply));
    if (settle_ms >= 0) {
        s_flow_on = true;
        ESP_LOGI(MGNW_TAG, "Hardware flow control on (RTS/CTS); modem confirmed after %d ms, CTS pin %d reads %d",
                 settle_ms, MODEM_UART_CTS_PIN, gpio_get_level(MODEM_UART_CTS_PIN));
        return;
    }
    ESP_LOGW(MGNW_TAG, "Flow control not confirmed (last reply \"%s\", CTS pin %d reads %d); turning it off",
             reply, MODEM_UART_CTS_PIN, gpio_get_level(MODEM_UART_CTS_PIN));
    set_esp32_flow(false);
    modem_at("AT+IFC=0,0", NULL, 0, 1000);     /*  The modem still hears us if only its sending is held  */
    if (wait_for_ifc("0,0", reply, sizeof(reply)) < 0) {
        ESP_LOGW(MGNW_TAG, "Modem not confirming flow control off (last reply \"%s\")", reply);
    }
    s_flow_on = false;
}

/*  Moves the link to the given rate: the modem first (AT+IPR, answered at the old rate),
 *  then the ESP32, then a check at the new rate. If the check fails, the modem is found
 *  again at whatever rate it is on and put back to the base rate. Command mode only.  */
static void set_link_baud(int target)
{
    if (target == s_uart_baud) {
        return;
    }
    int before = s_uart_baud;
    char cmd[24];
    snprintf(cmd, sizeof(cmd), "AT+IPR=%d", target);
    esp_err_t err = modem_at(cmd, NULL, 0, 2000);
    if (err != ESP_OK) {
        ESP_LOGW(MGNW_TAG, "Modem refused %s (%s); staying at %d baud", cmd, esp_err_to_name(err), before);
        return;
    }
    set_uart_baud(target);
    int settle_ms = wait_for_link();
    char reply[64] = {0};
    int reported = 0;
    const char *ipr;
    if (settle_ms >= 0 &&
        modem_at("AT+IPR?", reply, sizeof(reply), 2000) == ESP_OK &&
        (ipr = strstr(reply, "+IPR:")) != NULL && sscanf(ipr, "+IPR: %d", &reported) == 1 &&
        reported == target) {
        ESP_LOGI(MGNW_TAG, "Modem link changed from %d to %d baud (answered after %d ms)", before, target, settle_ms);
        return;
    }
    ESP_LOGW(MGNW_TAG, "No confirmation at %d baud (%s, reply \"%s\"); finding the modem again", target,
             settle_ms < 0 ? "no answer to AT" : "AT+IPR? wrong", reply);
    if (modem_sync_any_rate() && s_uart_baud != BW_MODEM_BASE_BAUD) {
        snprintf(cmd, sizeof(cmd), "AT+IPR=%d", BW_MODEM_BASE_BAUD);
        if (modem_at(cmd, NULL, 0, 2000) == ESP_OK) {
            set_uart_baud(BW_MODEM_BASE_BAUD);
            if (wait_for_link() < 0) {
                modem_sync_any_rate();      /*  Wherever it is, the link follows it  */
            }
        }
    }
    ESP_LOGW(MGNW_TAG, "Modem link is at %d baud for this session", s_uart_baud);
}

/*  Poll with AT until the modem answers or the boot time has passed  */
static bool wait_for_modem_response(void) {
    const TickType_t boot_wait = pdMS_TO_TICKS(BW_MODEM_BOOT_WAIT_MS);
    TickType_t start = xTaskGetTickCount();

    while ((xTaskGetTickCount() - start) < boot_wait) {
        if (modem_sync_any_rate()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

esp_err_t ensure_modem_on(void) {
    esp_err_t err;

    /* The driver/netif must exist before esp_modem can inspect or change mode. */
    if (dce == NULL || esp_netif == NULL) {
        s_uart_baud = BW_MODEM_BASE_BAUD;      /*  A new driver opens the UART at the base rate...  */
        s_flow_on = false;                      /*  ...and without flow control  */
        err = initialize_modem_drivers();
        if (err != ESP_OK) {
            ESP_LOGE(MGNW_TAG, "Failed to initialize modem drivers: %s",
                     esp_err_to_name(err));
            return err;
        }
    }

    set_esp32_flow(s_flow_on);                  /*  RTS held at clear to send, not floating  */
    ESP_LOGI(MGNW_TAG, "Checking modem power and operating mode... (CTS pin %d reads %d)",
             MODEM_UART_CTS_PIN, gpio_get_level(MODEM_UART_CTS_PIN));
    esp_err_t modem_error = modem_sync_any_rate() ? ESP_OK : ESP_ERR_TIMEOUT;

//    /* A live modem in PPP/data mode may not answer AT sync. Return it to command mode
//       first; do not pulse PWRKEY unless this recovery and a second sync both fail. */
//    if (modem_error != ESP_OK) {
//        ESP_LOGW(MGNW_TAG, "AT sync failed; requesting COMMAND mode before power cycling");
//        esp_err_t mode_error = esp_modem_set_mode(dce, ESP_MODEM_MODE_COMMAND);
//        if (mode_error == ESP_OK) {
//            vTaskDelay(pdMS_TO_TICKS(500));
//            modem_error = esp_modem_sync(dce);
//        } else {
//            ESP_LOGW(MGNW_TAG, "Could not switch to COMMAND mode: %s",
//                     esp_err_to_name(mode_error));
//        }
//    }

    err = log_modem_status("AT+CSQ");
    if (err == ESP_OK) {
        log_modem_status("AT+CEREG?");
    }
    if (err == ESP_OK) {
        log_modem_status("AT+CGATT?");
    }
    if (err == ESP_OK) {
        log_modem_status("AT+CGDCONT?");
    }
    if (err == ESP_OK) {
        log_modem_status("AT+QNWINFO");
    }
    if (err == ESP_OK) {
        log_modem_status("AT+CNUM");
    }

    /* The STATUS pin is not available. Reset first: an answer means the modem was on,
       so PWRKEY, which would turn it off, is only pulsed when reset gets no answer. */
    for (int attempt = 0;
         modem_error != ESP_OK && attempt < BW_MODEM_POWER_ATTEMPTS;
         ++attempt) {
        ESP_LOGW(MGNW_TAG, "Modem not responding; recovery attempt %d/%d",
                 attempt + 1, BW_MODEM_POWER_ATTEMPTS);
        pulse_modem_reset();
        if (!wait_for_modem_response()) {
            pulse_modem_power();
            if (!wait_for_modem_response()) {
                continue;
            }
        }
        modem_error = ESP_OK;
        /* AT can answer before the SIM and network stack are ready */
        vTaskDelay(pdMS_TO_TICKS(BW_MODEM_SETTLE_MS));
    }

    if (modem_error != ESP_OK) {
        ESP_LOGE(MGNW_TAG, "Modem did not respond after %d recovery attempts: %s",
                 BW_MODEM_POWER_ATTEMPTS, esp_err_to_name(modem_error));
        return modem_error;
    }

    ESP_LOGI(MGNW_TAG, "Modem is online and in command mode.");

    /*  Flow-control check (1.9.2): the ESP32 obeys CTS and drives RTS, but the RTS/CTS
     *  wiring is not proven, and the modem only uses them if AT+IFC says so. Logged
     *  only; nothing here changes either side.                                        */
    log_modem_status("AT+IFC?");
    ESP_LOGI(MGNW_TAG, "CTS pin %d reads %d with the modem on (0 = clear to send)",
             MODEM_UART_CTS_PIN, gpio_get_level(MODEM_UART_CTS_PIN));

    /*  This session's flow control and link rate, from the server's settings
     *  (off and the base rate unless set). Flow control first, so the faster rate has it.  */
    set_flow_control(g_settings.modem_flow_control != 0);
    set_link_baud((int) g_settings.modem_baud);

    err = configure_quectel_eg915(dce, esp_netif);
    if (err != ESP_OK) {
        return err;
    }
    
    return wait_for_cellular_ready();    
    //return configure_quectel_eg915(dce, esp_netif);
}


void ensure_modem_off(void) {
    int err = -1;
    esp_err_t modem_error = esp_modem_sync(dce);
    
    if (modem_error == ESP_OK) {
        ESP_LOGI(MGNW_TAG, "Modem is SYNCED and responding to AT.");
    }
    else {
       
        ESP_LOGI(MGNW_TAG, "Modem not SYNCED.  Requesting COMMAND mode");
        err = esp_modem_set_mode(dce, ESP_MODEM_MODE_COMMAND);
        if (err != ESP_OK) {
            ESP_LOGE(MGNW_TAG, "Failed to switch to COMMAND mode");
        }
        /*  TODO:  This assumes the modem is still operational, there may be a condition where it's not  */
        ESP_LOGI(MGNW_TAG, "Shutting Down MODEM");
        pulse_modem_power();
    }
}

static bool send_modem_power_off(void) {
    ESP_LOGI(MGNW_TAG, "Sending AT+QPOWD...");
    if (modem_at("AT+QPOWD=1", NULL, 0, 5000) != ESP_OK) {
        return false;
    }
    ESP_LOGI(MGNW_TAG, "Modem safely powered down via software.");
    return true;
}

void graceful_power_down(void) {
    ESP_LOGI(MGNW_TAG, "Stopping modem and PPP network interface...");
    
    if (dce != NULL) {
        /* Also fails when the modem was never in PPP mode, so the AT check below decides */
        if (esp_modem_set_mode(dce, ESP_MODEM_MODE_COMMAND) != ESP_OK) {
            ESP_LOGW(MGNW_TAG, "Could not confirm exit from PPP mode.");
        }
        vTaskDelay(pdMS_TO_TICKS(1000));

        /*  Back to the base rate, so the modem starts there next time even if it keeps
         *  the setting, and so firmware without the rate search (a rollback) finds it  */
        if (s_uart_baud != BW_MODEM_BASE_BAUD) {
            set_link_baud(BW_MODEM_BASE_BAUD);
        }

        /* PWRKEY is a toggle and could turn on a modem that is already off, so it is
           never used here. Reset recovers a hung modem and leaves one that is off alone. */
        if (!send_modem_power_off()) {
            ESP_LOGW(MGNW_TAG, "No response to QPOWD; resetting modem to find its state.");
            pulse_modem_reset();
            if (!wait_for_modem_response() || !send_modem_power_off()) {
                ESP_LOGW(MGNW_TAG, "Modem still silent after reset; treating it as off.");
            }
        }

        uart_flush_input(MODEM_UART_PORT);
        ESP_LOGI(MGNW_TAG, "Destroying modem driver objects...");
        esp_modem_destroy(dce);
        dce = NULL;
    }

    if (esp_netif != NULL) {
        esp_netif_destroy(esp_netif);
        esp_netif = NULL;
    }

    ESP_LOGI(MGNW_TAG, "Power down and driver teardown complete.");
}


void check_modem_down(void) {
    ESP_LOGI(MGNW_TAG, "(check_powered_down)  Checking Modem OFF...");
    if (dce == NULL) {
        ESP_LOGI(MGNW_TAG, "Modem driver is not initialized");
        return;
    }
    esp_err_t modem_error = esp_modem_sync(dce);
   
    // 1. Drop out of PPP mode back to AT command mode
    if (modem_error == ESP_OK) {
        ESP_LOGI(MGNW_TAG, "Modem is SYNCED and responding to AT.");
        vTaskDelay(pdMS_TO_TICKS(500)); // Allow AT interface to settle
        ESP_LOGI(MGNW_TAG, "Sending AT+QPOWD...");
        esp_err_t err = modem_at("AT+QPOWD=1", NULL, 0, 5000);
        
        if (err == ESP_OK) {
            ESP_LOGI(MGNW_TAG, "Modem safely powered down.");
        } else {
            ESP_LOGW(MGNW_TAG, "No response to QPOWD, forcing hardware fallback.");
            pulse_modem_power(); // Fallback to PWRKEY if software fails
            
            
            // 5. Clear the driver buffer cleanly so your next AT parser read starts fresh
            int length = 0;
            uart_get_buffered_data_len(UART_NUM_1, (size_t*)&length);
            if (length > 0) {
                uint8_t* junk = (uint8_t*) malloc(length);
                uart_read_bytes(UART_NUM_1, junk, length, 0);
                free(junk);
            }
        }
    } else {
        ESP_LOGI(MGNW_TAG, "MODEM is already OFF");
    }
}

void cleanup_modem_queues(void) {
    ESP_LOGI(MGNW_TAG, "Cleaning up ESP32 UART and modem instances (IDF 5.3)...");

    // 1. Destroy the esp_modem object
    // This safely detaches the modem from the netif layer and frees internal tasks
    if (dce != NULL) {
        esp_modem_destroy(dce);
        dce = NULL; 
    }

    // 2. Completely destroy the network interface 
    // This removes all active PPP/IP layer handlers automatically
    if (esp_netif != NULL) {
        esp_netif_destroy(esp_netif);
        esp_netif = NULL;
    }

//    // 3. Purge remaining remnants from the hardware UART FIFO
//    // Use the specific UART port instance connected to your EG915
//    uart_flush_input(UART_NUM_1);
//    uart_flush(UART_NUM_1); 
//
    ESP_LOGI(MGNW_TAG, "Cleanup finished. Ready for safe reboot sequence.");
}

static bool connect_time_socket(int fd, const struct sockaddr *address, socklen_t address_length) {
    int original_flags = fcntl(fd, F_GETFL, 0);
    if (original_flags < 0 || fcntl(fd, F_SETFL, original_flags | O_NONBLOCK) < 0) {
        return false;
    }

    int connect_result = connect(fd, address, address_length);
    if (connect_result != 0 && errno != EINPROGRESS) {
        fcntl(fd, F_SETFL, original_flags);
        return false;
    }

    if (connect_result != 0) {
        fd_set write_fds;
        FD_ZERO(&write_fds);
        FD_SET(fd, &write_fds);
        struct timeval timeout = {.tv_sec = 15, .tv_usec = 0};
        int select_result = select(fd + 1, NULL, &write_fds, NULL, &timeout);
        if (select_result <= 0) {
            if (select_result == 0) {
                errno = ETIMEDOUT;
            }
            fcntl(fd, F_SETFL, original_flags);
            return false;
        }

        int socket_error = 0;
        socklen_t error_length = sizeof(socket_error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &socket_error, &error_length) != 0 ||
            socket_error != 0) {
            if (socket_error != 0) {
                errno = socket_error;
            }
            fcntl(fd, F_SETFL, original_flags);
            return false;
        }
    }

    return fcntl(fd, F_SETFL, original_flags) == 0;
}

time_t get_network_time(const char *hostname) {
    int time_sock;
    struct addrinfo hints, *servinfo, *p;
    int rv;
    uint32_t network_time = 0;
    time_t current_time = 0;

    // Set up address criteria
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;     // Works with IPv4 or IPv6
    hints.ai_socktype = SOCK_STREAM; // TCP stream sockets

    // Resolve the server hostname
    if ((rv = getaddrinfo(hostname, "37", &hints, &servinfo)) != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", strerror(rv));
        return 0;
    }

    // Loop through results and connect to the first available
    for (p = servinfo; p != NULL; p = p->ai_next) {
        if ((time_sock = socket(p->ai_family, p->ai_socktype, p->ai_protocol)) == -1) {
            /*  No socket established , try next in for loop  */
            continue;
        }
        struct timeval receive_timeout = {.tv_sec = 15, .tv_usec = 0};
        if (setsockopt(time_sock, SOL_SOCKET, SO_RCVTIMEO,
                       &receive_timeout, sizeof(receive_timeout)) != 0 ||
            !connect_time_socket(time_sock, p->ai_addr, p->ai_addrlen)) {
            /*  Couldn't connect, close the socket and try next in for loop  */
            close(time_sock);
            continue;
        }
        /*  Reached here, successful connection and valid socket, break out of for loop  */ 
        break; 
    }
    if (p == NULL) {
        fprintf(stderr, "Failed to connect to %s\n", hostname);
        freeaddrinfo(servinfo);
        return 0;
    }

    freeaddrinfo(servinfo); // Free the linked list

    // Read the 4-byte time value from the server
    ssize_t numbytes = recv(time_sock, &network_time, sizeof(network_time), 0);
    close(time_sock);

    if (numbytes < (ssize_t)sizeof(network_time)) {
        fprintf(stderr, "Failed to receive full 4-byte time payload\n");
        return 0;
    }

    // Convert from network byte order (Big Endian) to host byte order
    network_time = ntohl(network_time);

    // Convert RFC 868 time (since 1900) to Unix time (since 1970)
    if (network_time >= BW_SECONDS_1900_TO_1970) {
        current_time = (time_t)(network_time - BW_SECONDS_1900_TO_1970);
    } else {
        fprintf(stderr, "Received invalid or wrapped timestamp\n");
        return 0;
    }
    return current_time;
}


esp_err_t   display_modem_state() {
esp_err_t err = ESP_OK;

    /*
    The key responses are:

        AT+CSQ: 99,99 — signal strength is unknown or unavailable.
        AT+CEREG?: 0,0 — the modem is not registered.
        AT+CGATT?: 0 — it is not attached to packet service.
        AT+QNWINFO: NO SERVICE — the modem reports no cellular network.
        The PPP “user interrupt” follows this failed connection attempt; it doesn’t explain why the modem has no service. Changing the PPP timeout or server settings won’t resolve the underlying issue.


        Check the SIM is active and unlocked, the antenna and RF connections are correct, and the modem has adequate power and coverage.
        For a useful next diagnostic, query AT+CPIN?, AT+CFUN?, and AT+COPS?; then enable detailed registration reporting with AT+CEREG=2 and query AT+CEREG? again. 
        Once registered, verify AT+CGATT? reports 1.

        One additional item to verify after registration: your log’s AT+CGDCONT? output shows context 9 using i-smsr.net, but not the expected context 1 using eapn1.net. 
        Check that context 1 is actually configured with the carrier’s required data APN.

    */



//    if (dce != NULL) {
//        esp_modem_dce_state_t state;
//        esp_err_t err = esp_modem_get_state(dce, &state);
//        if (err == ESP_OK) {
//            ESP_LOGI(MGNW_TAG, "Modem State: %d", state);
//        } else {
//            ESP_LOGE(MGNW_TAG, "Failed to get modem state: %s", esp_err_to_name(err));
//        }
//    } else {
//        ESP_LOGW(MGNW_TAG, "DCE handle is NULL; cannot display modem state.");
//    }

    return err;
}

