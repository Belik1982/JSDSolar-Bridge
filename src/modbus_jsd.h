#pragma once

#include "app_state.h"
#include <stddef.h>
#include <stdint.h>

// Verified pins from factory firmware disassembly (U.COM-2.CT6K.WIFI CN7901)
#define JSD_UART_PORT   UART_NUM_1
#define JSD_UART_TX_PIN 39
#define JSD_UART_RX_PIN 38

void   modbus_jsd_init(void);
void   modbus_jsd_apply_config(void);
void   modbus_jsd_refresh_settings(void);
int    modbus_jsd_enqueue_write(const char *key, uint16_t raw, uint32_t *out_req_id, char *err_buf, size_t err_sz);
size_t modbus_jsd_compute_audit(const InverterSettings *cfg, const InverterState *inv,
                                const JkBmsState *bms, InvAuditIssue *out, size_t max_out,
                                uint8_t *out_err_cnt, uint8_t *out_warn_cnt);
