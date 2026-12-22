/* SPDX-License-Identifier: MPL-1.1 */
#ifndef PTP_MANAGEMENT_H
#define PTP_MANAGEMENT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PTP_DEFAULT_DATA_SET 0x2000
#define PTP_CURRENT_DATA_SET 0x2001
#define PTP_PARENT_DATA_SET 0x2002
#define PTP_TIME_PROPERTIES_DATA_SET 0x2003
#define PTP_PORT_DATA_SET 0x2004
#define PTP_GET_SIZE 54

typedef struct {
	int have_default, have_current, have_parent, have_time, have_port;
	unsigned domain, port_number, port_state;
	unsigned clock_class, clock_accuracy, variance, priority1, priority2;
	unsigned time_flags, time_source;
	int utc_offset;
	double offset_ns, delay_ns;
	char clock_identity[24], grandmaster_identity[24];
} ptp_data_t;

void ptp_make_get(uint8_t packet[PTP_GET_SIZE], const uint8_t client[10],
	uint16_t sequence, unsigned domain, unsigned transport_specific, unsigned port, uint16_t id);
/* 1: decoded; 0: unrelated; -1: malformed response or management error. */
int ptp_parse_reply(const uint8_t *packet, size_t size, const uint8_t client[10],
	uint16_t sequence, unsigned domain, unsigned transport_specific, uint16_t id, ptp_data_t *data);
const char *ptp_port_state(unsigned state);

#ifdef __cplusplus
}
#endif
#endif
