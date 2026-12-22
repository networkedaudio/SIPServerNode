/* SPDX-License-Identifier: MPL-1.1 */
#include "ptp_management.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "line %d: %s\n", __LINE__, #condition); failures++; } } while (0)
static const uint8_t client[10] = { 1, 2, 3, 4, 5, 6, 7, 8, 0, 1 };

static size_t reply(uint8_t packet[128], uint16_t id, unsigned data_size)
{
	unsigned size = PTP_GET_SIZE + data_size;
	memset(packet, 0, 128);
	ptp_make_get(packet, client, 7, 0, 0, 1, id);
	packet[2] = (uint8_t)(size >> 8); packet[3] = (uint8_t)size;
	memcpy(packet + 34, client, 10);
	packet[46] = 2;
	packet[50] = 0; packet[51] = (uint8_t)(data_size + 2);
	return size;
}

static void requests(void)
{
	uint8_t packet[PTP_GET_SIZE];
	ptp_make_get(packet, client, 0x1234, 24, 1, 2, PTP_PORT_DATA_SET);
	CHECK(packet[0] == 0x1d && packet[1] == 2 && packet[3] == 54 && packet[4] == 24);
	CHECK(!memcmp(packet + 20, client, 10));
	CHECK(packet[30] == 0x12 && packet[31] == 0x34);
	CHECK(packet[34] == 0xff && packet[41] == 0xff && packet[42] == 0 && packet[43] == 2);
	CHECK(packet[44] == 0 && packet[45] == 0 && packet[46] == 0);
	CHECK(packet[49] == 1 && packet[51] == 2 && packet[52] == 0x20 && packet[53] == 4);
}

static void datasets(void)
{
	uint8_t packet[128];
	ptp_data_t data = { 0 };
	size_t size = reply(packet, PTP_DEFAULT_DATA_SET, 20);
	memcpy(packet + 64, client, 8);
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_DEFAULT_DATA_SET, &data) == 1);
	CHECK(data.have_default && !strcmp(data.clock_identity, "010203.0405.060708") && data.domain == 0);
	size = reply(packet, PTP_CURRENT_DATA_SET, 18);
	memset(packet + 56, 0xff, 6); packet[62] = 0x80; packet[63] = 0;
	packet[69] = 0x01; packet[70] = 0x80;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_CURRENT_DATA_SET, &data) == 1);
	CHECK(data.have_current && data.offset_ns == -0.5 && data.delay_ns == 1.5);
	size = reply(packet, PTP_PARENT_DATA_SET, 32);
	packet[72] = 100; packet[73] = 6; packet[74] = 0x20; packet[75] = 1; packet[76] = 2; packet[77] = 110;
	memcpy(packet + 78, client, 8);
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_PARENT_DATA_SET, &data) == 1);
	CHECK(data.have_parent && data.clock_class == 6 && data.clock_accuracy == 0x20 && data.variance == 258);
	CHECK(data.priority1 == 100 && data.priority2 == 110 && !strcmp(data.grandmaster_identity, "010203.0405.060708"));
	size = reply(packet, PTP_TIME_PROPERTIES_DATA_SET, 4);
	packet[55] = 37; packet[56] = 0x3c; packet[57] = 0x20;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_TIME_PROPERTIES_DATA_SET, &data) == 1);
	CHECK(data.have_time && data.utc_offset == 37 && data.time_flags == 0x3c && data.time_source == 0x20);
	packet[54] = 0xff; packet[55] = 0xff;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_TIME_PROPERTIES_DATA_SET, &data) == 1 && data.utc_offset == -1);
	size = reply(packet, PTP_PORT_DATA_SET, 26);
	packet[63] = 1; packet[64] = 9;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == 1);
	CHECK(data.have_port && data.port_number == 1 && data.port_state == 9);
	CHECK(!strcmp(ptp_port_state(9), "slave") && !strcmp(ptp_port_state(6), "master") && !strcmp(ptp_port_state(255), "unknown"));
}

static void malformed_and_unrelated(void)
{
	uint8_t packet[128];
	ptp_data_t data = { 0 };
	size_t size = reply(packet, PTP_PORT_DATA_SET, 26), i;
	packet[63] = 1; packet[64] = 9;
	for (i = 0; i < size; i++) CHECK(ptp_parse_reply(packet, i, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == -1);
	CHECK(!data.have_port);
	CHECK(ptp_parse_reply(packet, size, client, 8, 0, 0, PTP_PORT_DATA_SET, &data) == 0);
	CHECK(ptp_parse_reply(packet, size, client, 7, 1, 0, PTP_PORT_DATA_SET, &data) == 0);
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 1, PTP_PORT_DATA_SET, &data) == 0);
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_CURRENT_DATA_SET, &data) == 0);
	packet[34] ^= 1;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == 0);
	packet[34] ^= 1;
	packet[46] = 0;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == -1);
	packet[46] = 2; packet[49] = 2;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == -1);
	packet[49] = 1; packet[51]--;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == -1);
	packet[51]++; packet[64] = 255;
	CHECK(ptp_parse_reply(packet, size, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == -1);
	CHECK(!data.have_port);
	CHECK(ptp_parse_reply(NULL, 0, client, 7, 0, 0, PTP_PORT_DATA_SET, &data) == -1);
}

int main(void)
{
	requests(); datasets(); malformed_and_unrelated();
	if (failures) { fprintf(stderr, "%d PTP management checks failed\n", failures); return 1; }
	puts("PTP management checks passed");
	return 0;
}
