/* SPDX-License-Identifier: MPL-1.1 */
#include "ptp_management.h"
#include <stdio.h>
#include <string.h>

static unsigned get16(const uint8_t *p)
{
	return ((unsigned)p[0] << 8) | p[1];
}

static void put16(uint8_t *p, unsigned value)
{
	p[0] = (uint8_t)(value >> 8);
	p[1] = (uint8_t)value;
}

static double scaled_ns(const uint8_t *p)
{
	uint64_t value = 0;
	unsigned i;
	for (i = 0; i < 8; i++) value = (value << 8) | p[i];
	return (value >> 63) ? -(double)(~value + 1) / 65536.0 : (double)value / 65536.0;
}

static void identity(char out[24], const uint8_t *p)
{
	snprintf(out, 24, "%02x%02x%02x.%02x%02x.%02x%02x%02x",
		(unsigned)p[0], (unsigned)p[1], (unsigned)p[2], (unsigned)p[3],
		(unsigned)p[4], (unsigned)p[5], (unsigned)p[6], (unsigned)p[7]);
}

void ptp_make_get(uint8_t packet[PTP_GET_SIZE], const uint8_t client[10],
	uint16_t sequence, unsigned domain, unsigned transport_specific, unsigned port, uint16_t id)
{
	memset(packet, 0, PTP_GET_SIZE);
	packet[0] = (uint8_t)((transport_specific << 4) | 0x0d);
	packet[1] = 2;
	put16(packet + 2, PTP_GET_SIZE);
	packet[4] = (uint8_t)domain;
	memcpy(packet + 20, client, 10);
	put16(packet + 30, sequence);
	packet[32] = 4;
	packet[33] = 0x7f;
	memset(packet + 34, 0xff, 8);
	put16(packet + 42, port);
	put16(packet + 48, 1);
	put16(packet + 50, 2);
	put16(packet + 52, id);
}

int ptp_parse_reply(const uint8_t *packet, size_t size, const uint8_t client[10],
	uint16_t sequence, unsigned domain, unsigned transport_specific, uint16_t id, ptp_data_t *data)
{
	unsigned length, tlv_length, required;
	const uint8_t *p;
	if (!packet || !client || !data || size < PTP_GET_SIZE) return -1;
	if (packet[0] != (uint8_t)((transport_specific << 4) | 0x0d) ||
		(packet[1] & 0x0f) != 2 || packet[4] != domain ||
		get16(packet + 30) != sequence || memcmp(packet + 34, client, 10)) return 0;
	length = get16(packet + 2);
	tlv_length = get16(packet + 50);
	if (length != size || tlv_length < 2 || tlv_length != length - 52 || (packet[46] & 0x0f) != 2) return -1;
	if (get16(packet + 48) == 2) return -1;
	if (get16(packet + 48) != 1 || get16(packet + 52) != id) return 0;
	switch (id) {
	case PTP_DEFAULT_DATA_SET: required = 20; break;
	case PTP_CURRENT_DATA_SET: required = 18; break;
	case PTP_PARENT_DATA_SET: required = 32; break;
	case PTP_TIME_PROPERTIES_DATA_SET: required = 4; break;
	case PTP_PORT_DATA_SET: required = 26; break;
	default: return -1;
	}
	if (tlv_length != required + 2) return -1;
	p = packet + 54;
	switch (id) {
	case PTP_DEFAULT_DATA_SET:
		if (p[18] != domain) return -1;
		identity(data->clock_identity, p + 10);
		data->domain = p[18];
		data->have_default = 1;
		break;
	case PTP_CURRENT_DATA_SET:
		data->offset_ns = scaled_ns(p + 2);
		data->delay_ns = scaled_ns(p + 10);
		data->have_current = 1;
		break;
	case PTP_PARENT_DATA_SET:
		data->priority1 = p[18];
		data->clock_class = p[19];
		data->clock_accuracy = p[20];
		data->variance = get16(p + 21);
		data->priority2 = p[23];
		identity(data->grandmaster_identity, p + 24);
		data->have_parent = 1;
		break;
	case PTP_TIME_PROPERTIES_DATA_SET:
		data->utc_offset = (int)get16(p);
		if (data->utc_offset > 32767) data->utc_offset -= 65536;
		data->time_flags = p[2];
		data->time_source = p[3];
		data->have_time = 1;
		break;
	case PTP_PORT_DATA_SET:
		if (p[10] < 1 || p[10] > 9) return -1;
		data->port_number = get16(p + 8);
		data->port_state = p[10];
		data->have_port = 1;
		break;
	}
	return 1;
}

const char *ptp_port_state(unsigned state)
{
	static const char *states[] = { "unknown", "initializing", "faulty", "disabled",
		"listening", "pre_master", "master", "passive", "uncalibrated", "slave" };
	return state < sizeof(states) / sizeof(states[0]) ? states[state] : "unknown";
}
