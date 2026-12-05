/*
 * mgnetwork.h
 *
 *  Created on: 15 Jun 2026
 *      Author: gardn
 */

#ifndef MGNETWORK_H_
#define MGNETWORK_H_
#include "base.h"

#include "esp_log.h"
#include "esp_modem_api.h"
#include "esp_netif_ppp.h"


/* Declare this in mgnetwork.h, which hello_world_main.c already includes. */
esp_err_t initialize_modem_drivers(void);

void ensure_modem_off(void);
void graceful_power_down(void);
void check_modem_down(void);
void cleanup_modem_queues();
esp_err_t configure_quectel_eg915(esp_modem_dce_t *dce, esp_netif_t *esp_netif);

/**
 * Check modem power state and brings it up if necessary  
 */
esp_err_t ensure_modem_on(void);
esp_err_t   display_modem_state();

esp_err_t wait_for_cellular_ready(void);

/*  The mobile network found by the last successful registration, for the status
 *  report sent on each connection. Empty strings and csq 99 when not known.         */
typedef struct {                /*  The serving cell, from AT+QENG="servingcell" (LTE)  */
    bool valid;
    int mcc, mnc;
    uint32_t cell_id;           /*  28-bit E-UTRAN cell id: mast (eNB) = id >> 8, sector = id & 0xff  */
    uint32_t tac;               /*  Tracking area code  */
    int pci, earfcn, band;      /*  Physical cell id, channel, LTE band  */
    int rsrp, rsrq, rssi, sinr; /*  dBm, dB, dBm, dB  */
} bw_cell_t;

typedef struct {
    char operator_name[24];     /*  AT+COPS?, e.g. "EE"                              */
    char network_code[8];       /*  MCC+MNC from AT+QNWINFO, e.g. "23430"            */
    char radio[32];             /*  Technology and band from AT+QNWINFO, e.g. "FDD LTE B3"
                                    (the HELLO carries the first 20 characters)        */
    int csq;                    /*  AT+CSQ rssi: 0-31 (-113 dBm + 2 dBm per step), 99 unknown  */
    char serving_cell[200];     /*  AT+QENG="servingcell" reply, raw, on one line    */
    bw_cell_t cell;             /*  ...and parsed                                     */
    char neighbours[800];       /*  AT+QENG="neighbourcell" "+QENG:" lines, raw, '\n' after each  */
    int neighbour_count;
} bw_network_info_t;

const bw_network_info_t *network_info(void);

/*  The modem serial link's rate this session (baud)  */
int modem_link_baud(void);

/*  True if RTS/CTS flow control is on at both ends this session (1.9.3)  */
bool modem_flow_on(void);

/*  Logs the serial link's state (CTS level, whether the ESP32's output is draining),
 *  after a network failure, to tell a stuck link from a stalled network  */
void modem_link_diag(const char *when);



#endif /* MGNETWORK_H_ */
