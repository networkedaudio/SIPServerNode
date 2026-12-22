#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#endif

#include <switch.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define AES67_MAX_STREAMS 8
#define AES67_MAX_CHANNELS 8
#define AES67_RING_SECONDS 2
#define AES67_CODEC_MS 10
#define AES67_MAX_PACKET 2048
#define AES67_MAX_PAYLOAD 1400
#define AES67_MAX_PACKET_SAMPLES 960
#define AES67_DEFAULT_TAI_OFFSET 37

SWITCH_MODULE_LOAD_FUNCTION(mod_aes67_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_aes67_shutdown);
SWITCH_MODULE_DEFINITION(mod_aes67, mod_aes67_load, mod_aes67_shutdown, NULL);

static switch_memory_pool_t *module_pool;
static switch_endpoint_interface_t *aes67_endpoint_interface;

typedef struct aes67_ring_s {
	int16_t *samples;
	uint32_t capacity;
	uint32_t head;
	uint32_t tail;
	uint32_t count;
	uint64_t overruns;
} aes67_ring_t;

typedef struct aes67_stream_s {
	char name[64];
	char group[64];
	char interface_ip[64];
	unsigned port;
	unsigned sample_rate;
	unsigned channels;
	unsigned packet_ms;
	unsigned packet_samples;
	unsigned bits;
	unsigned payload_type;
	unsigned tai_offset;
	unsigned ring_capacity;
	switch_socket_t *socket;
	switch_sockaddr_t *bind_addr;
	switch_sockaddr_t *group_addr;
	switch_sockaddr_t *interface_addr;
	switch_thread_t *rx_thread;
	switch_thread_t *tx_thread;
	switch_sockaddr_t *from_addr;
	switch_mutex_t *mutex;
	switch_timer_t tx_timer;
	switch_bool_t timer_ready;
	volatile switch_atomic_t running;
	switch_bool_t rx_active[AES67_MAX_CHANNELS];
	switch_bool_t tx_active[AES67_MAX_CHANNELS];
	aes67_ring_t rx_ring[AES67_MAX_CHANNELS];
	aes67_ring_t tx_ring[AES67_MAX_CHANNELS];
	uint16_t tx_sequence;
	uint32_t tx_ssrc;
	uint32_t rx_ssrc;
	uint16_t rx_sequence;
	switch_bool_t rx_sequence_valid;
	uint64_t malformed_packets;
	uint64_t transmit_errors;
	uint8_t tx_packet[AES67_MAX_PACKET];
	int16_t tx_interleaved[AES67_MAX_CHANNELS * 960];
} aes67_stream_t;

typedef struct aes67_channel_s {
	aes67_stream_t *stream;
	unsigned channel;
	switch_core_session_t *session;
	switch_codec_t read_codec;
	switch_codec_t write_codec;
	switch_timer_t read_timer;
	switch_bool_t read_timer_ready;
	switch_frame_t read_frame;
	int16_t read_buffer[480];
	switch_bool_t active;
} aes67_channel_t;

static struct {
	aes67_stream_t streams[AES67_MAX_STREAMS];
	unsigned stream_count;
} globals;

static unsigned aes67_sample_width(const aes67_stream_t *stream)
{
	return stream->bits / 8;
}

static unsigned aes67_parse_uint(const char *text, unsigned default_value)
{
	char *end;
	unsigned long value;
	if (zstr(text)) return default_value;
	if (*text == '-') return 0;
	errno = 0;
	value = strtoul(text, &end, 10);
	if (errno || end == text || *end || value > UINT_MAX) return 0;
	return (unsigned)value;
}

static uint32_t aes67_timestamp_from_time(switch_time_t tai_us, unsigned sample_rate)
{
	uint64_t time_us = (uint64_t)tai_us;
	return (uint32_t)(((time_us / 1000000ULL) * sample_rate) +
		(((time_us % 1000000ULL) * sample_rate) / 1000000ULL));
}

static uint16_t aes67_get16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t aes67_get32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
		((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void aes67_put16(uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)(value >> 8);
	p[1] = (uint8_t)value;
}

static void aes67_put32(uint8_t *p, uint32_t value)
{
	p[0] = (uint8_t)(value >> 24);
	p[1] = (uint8_t)(value >> 16);
	p[2] = (uint8_t)(value >> 8);
	p[3] = (uint8_t)value;
}

static switch_bool_t aes67_parse_rtp(aes67_stream_t *stream, const uint8_t *packet,
									 size_t packet_size, const uint8_t **payload,
									 size_t *payload_size, uint16_t *sequence,
									 uint32_t *timestamp, uint32_t *ssrc)
{
	size_t offset, end, extension_size;
	unsigned padding;

	if (!packet || packet_size < 12 || (packet[0] >> 6) != 2 ||
		(unsigned)(packet[1] & 0x7f) != stream->payload_type) {
		return SWITCH_FALSE;
	}

	offset = 12 + ((size_t)(packet[0] & 0x0f) * 4);
	if (offset > packet_size) return SWITCH_FALSE;
	if (packet[0] & 0x10) {
		if (packet_size - offset < 4) return SWITCH_FALSE;
		extension_size = (size_t)aes67_get16(packet + offset + 2) * 4;
		offset += 4;
		if (extension_size > packet_size - offset) return SWITCH_FALSE;
		offset += extension_size;
	}

	end = packet_size;
	if (packet[0] & 0x20) {
		if (end == offset) return SWITCH_FALSE;
		padding = packet[end - 1];
		if (!padding || padding > end - offset) return SWITCH_FALSE;
		end -= padding;
	}

	if (end <= offset || (end - offset) % (stream->channels * aes67_sample_width(stream))) {
		return SWITCH_FALSE;
	}
	*payload = packet + offset;
	*payload_size = end - offset;
	*sequence = aes67_get16(packet + 2);
	*timestamp = aes67_get32(packet + 4);
	*ssrc = aes67_get32(packet + 8);
	return SWITCH_TRUE;
}

static int16_t aes67_decode_sample(const uint8_t *data, unsigned bits)
{
	if (bits == 16) {
		uint16_t value = aes67_get16(data);
		return (int16_t)(value <= (uint16_t)32767 ? (int32_t)value : (int32_t)value - 65536);
	}
	if (bits == 24) {
		uint32_t value = ((uint32_t)data[0] << 16) | ((uint32_t)data[1] << 8) | data[2];
		int32_t signed_value = (value & 0x800000) ? (int32_t)value - 0x1000000 : (int32_t)value;
		return (int16_t)(signed_value / 256);
	}
	{
		uint32_t value = aes67_get32(data);
		int64_t signed_value = (value & 0x80000000U) ? (int64_t)value - 0x100000000LL : (int64_t)value;
		return (int16_t)(signed_value / 65536);
	}
}

static void aes67_encode_sample(uint8_t *data, unsigned bits, int16_t sample)
{
	if (bits == 16) {
		aes67_put16(data, (uint16_t)sample);
	} else if (bits == 24) {
		uint32_t value = (uint32_t)((int32_t)sample * 256);
		data[0] = (uint8_t)(value >> 16);
		data[1] = (uint8_t)(value >> 8);
		data[2] = (uint8_t)value;
	} else {
		aes67_put32(data, (uint32_t)((int64_t)sample * 65536));
	}
}

static uint32_t aes67_ring_read(aes67_ring_t *ring, int16_t *output, uint32_t requested)
{
	uint32_t count = requested < ring->count ? requested : ring->count;
	uint32_t i;
	for (i = 0; i < count; i++) {
		output[i] = ring->samples[ring->head];
		ring->head = (ring->head + 1) % ring->capacity;
	}
	ring->count -= count;
	return count;
}

static void aes67_ring_write(aes67_ring_t *ring, const int16_t *input, uint32_t count)
{
	uint32_t i;
	if (count > ring->capacity) {
		input += count - ring->capacity;
		ring->overruns += count - ring->capacity;
		count = ring->capacity;
	}
	if (count > ring->capacity - ring->count) {
		uint32_t discard = count - (ring->capacity - ring->count);
		ring->head = (ring->head + discard) % ring->capacity;
		ring->count -= discard;
		ring->overruns += discard;
	}
	for (i = 0; i < count; i++) {
		ring->samples[ring->tail] = input[i];
		ring->tail = (ring->tail + 1) % ring->capacity;
	}
	ring->count += count;
}

static void *SWITCH_THREAD_FUNC aes67_rx_worker(switch_thread_t *thread, void *data)
{
	aes67_stream_t *stream = (aes67_stream_t *)data;
	uint8_t packet[AES67_MAX_PACKET];
	(void)thread;

	while (switch_atomic_read(&stream->running)) {
		size_t length = sizeof(packet);
		switch_status_t status = switch_socket_recvfrom(stream->from_addr, stream->socket, 0, (char *)packet, &length);
		if (!switch_atomic_read(&stream->running)) break;
		if (status == SWITCH_STATUS_TIMEOUT) continue;
		if (status != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
				"mod_aes67: receive failed on stream '%s' (status %d)\n", stream->name, status);
			switch_yield(10000);
			continue;
		}
		{
			const uint8_t *payload;
			size_t payload_size;
			uint16_t sequence;
			uint32_t timestamp, ssrc;
			unsigned frames, frame, channel;
			size_t width;
			if (!aes67_parse_rtp(stream, packet, length, &payload, &payload_size,
							 &sequence, &timestamp, &ssrc)) {
				stream->malformed_packets++;
				if ((stream->malformed_packets % 100) == 1) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						"mod_aes67: discarding malformed or unexpected RTP packets on '%s' (count=%" SWITCH_UINT64_T_FMT ")\n",
						stream->name, stream->malformed_packets);
				}
				continue;
			}
			width = aes67_sample_width(stream);
			frames = (unsigned)(payload_size / (stream->channels * width));
			if (frames != stream->packet_samples) {
				stream->malformed_packets++;
				continue;
			}
			switch_mutex_lock(stream->mutex);
			if (stream->rx_sequence_valid && ssrc == stream->rx_ssrc && (int16_t)(sequence - stream->rx_sequence) <= 0) {
				switch_mutex_unlock(stream->mutex);
				continue;
			}
			stream->rx_sequence = sequence;
			stream->rx_ssrc = ssrc;
			stream->rx_sequence_valid = SWITCH_TRUE;
			for (frame = 0; frame < frames; frame++) {
				for (channel = 0; channel < stream->channels; channel++) {
					if (stream->rx_active[channel]) {
						int16_t sample = aes67_decode_sample(payload + ((size_t)frame * stream->channels + channel) * width, stream->bits);
						aes67_ring_write(&stream->rx_ring[channel], &sample, 1);
					}
				}
			}
			switch_mutex_unlock(stream->mutex);
			(void)timestamp;
		}
	}
	return NULL;
}

static void *SWITCH_THREAD_FUNC aes67_tx_worker(switch_thread_t *thread, void *data)
{
	aes67_stream_t *stream = (aes67_stream_t *)data;
	uint8_t *packet = stream->tx_packet;
	int16_t *interleaved = stream->tx_interleaved;
	uint32_t frame, timestamp = 0;
	unsigned channel;
	switch_time_t tai_now;
	switch_bool_t timestamp_initialized = SWITCH_FALSE;
	(void)thread;

	while (switch_atomic_read(&stream->running)) {
		if (switch_core_timer_next(&stream->tx_timer) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
				"mod_aes67: TX pacing timer failed on stream '%s'\n", stream->name);
			break;
		}
		if (!switch_atomic_read(&stream->running)) break;
		if (stream->packet_samples > AES67_MAX_PACKET_SAMPLES) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
				"mod_aes67: packet sample count exceeded the TX buffer on stream '%s'\n", stream->name);
			break;
		}
		switch_mutex_lock(stream->mutex);
		for (channel = 0; channel < stream->channels; channel++) {
			int16_t channel_samples[AES67_MAX_PACKET_SAMPLES] = { 0 };
			uint32_t available = stream->tx_active[channel] ?
				aes67_ring_read(&stream->tx_ring[channel], channel_samples, stream->packet_samples) : 0;
			if (available < stream->packet_samples) {
				memset(channel_samples + available, 0,
					(stream->packet_samples - available) * sizeof(int16_t));
			}
			for (frame = 0; frame < stream->packet_samples; frame++) {
				interleaved[frame * stream->channels + channel] = channel_samples[frame];
			}
		}
		switch_mutex_unlock(stream->mutex);

		if (!timestamp_initialized) {
			tai_now = switch_time_now() + ((switch_time_t)stream->tai_offset * 1000000);
			timestamp = aes67_timestamp_from_time(tai_now, stream->sample_rate);
			timestamp_initialized = SWITCH_TRUE;
		}
		packet[0] = 0x80;
		packet[1] = (uint8_t)stream->payload_type;
		aes67_put16(packet + 2, stream->tx_sequence++);
		aes67_put32(packet + 4, timestamp);
		aes67_put32(packet + 8, stream->tx_ssrc);
		{
			unsigned sample;
			size_t width = aes67_sample_width(stream);
			for (sample = 0; sample < stream->packet_samples * stream->channels; sample++) {
				aes67_encode_sample(packet + 12 + (size_t)sample * width, stream->bits, interleaved[sample]);
			}
			{
				switch_size_t length = (switch_size_t)(12 + (size_t)sample * width);
				if (switch_socket_sendto(stream->socket, stream->group_addr, 0, (const char *)packet, &length) != SWITCH_STATUS_SUCCESS) {
					stream->transmit_errors++;
					if ((stream->transmit_errors % 100) == 1) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							"mod_aes67: transmit failed on stream '%s' (count=%" SWITCH_UINT64_T_FMT ")\n",
							stream->name, stream->transmit_errors);
					}
				}
			}
		}
		timestamp += stream->packet_samples;
	}
	return NULL;
}

static aes67_stream_t *aes67_find_stream(const char *name)
{
	unsigned i;
	for (i = 0; i < globals.stream_count; i++) {
		if (!strcasecmp(globals.streams[i].name, name)) return &globals.streams[i];
	}
	return NULL;
}

static switch_status_t aes67_configure_stream(switch_xml_t node, aes67_stream_t *stream)
{
	const char *name = switch_xml_attr_soft(node, "name");
	const char *group = switch_xml_attr_soft(node, "group");
	const char *iface = switch_xml_attr_soft(node, "interface");
	const char *value;
	unsigned width, max_samples, packet_bytes, i;
	struct in_addr address;
	switch_threadattr_t *attr;
	switch_status_t thread_status;

	if (zstr(name) || zstr(group) || strlen(name) >= sizeof(stream->name) || strlen(group) >= sizeof(stream->group)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: stream requires valid name and group attributes\n");
		return SWITCH_STATUS_FALSE;
	}
	switch_copy_string(stream->name, name, sizeof(stream->name));
	switch_copy_string(stream->group, group, sizeof(stream->group));
	if (!zstr(iface)) switch_copy_string(stream->interface_ip, iface, sizeof(stream->interface_ip));

	value = switch_xml_attr_soft(node, "port");
	stream->port = aes67_parse_uint(value, 5004);
	value = switch_xml_attr_soft(node, "sample-rate");
	stream->sample_rate = aes67_parse_uint(value, 48000);
	value = switch_xml_attr_soft(node, "channels");
	stream->channels = aes67_parse_uint(value, 2);
	value = switch_xml_attr_soft(node, "packet-time");
	stream->packet_ms = aes67_parse_uint(value, 1);
	value = switch_xml_attr_soft(node, "format");
	stream->bits = zstr(value) || !strcasecmp(value, "L16") ? 16 :
		!strcasecmp(value, "L24") ? 24 : !strcasecmp(value, "L32") ? 32 : 0;
	value = switch_xml_attr_soft(node, "payload-type");
	stream->payload_type = aes67_parse_uint(value, 96);
	value = switch_xml_attr_soft(node, "tai-utc-offset");
	stream->tai_offset = aes67_parse_uint(value, AES67_DEFAULT_TAI_OFFSET);

	if ((stream->sample_rate != 44100 && stream->sample_rate != 48000) ||
		stream->channels < 1 || stream->channels > AES67_MAX_CHANNELS ||
		stream->port < 1 || stream->port > 65535 ||
		stream->payload_type < 96 || stream->payload_type > 127 || !stream->bits ||
		!stream->packet_ms || stream->packet_ms > 20 ||
		(stream->sample_rate * stream->packet_ms) % 1000 != 0 || stream->tai_offset > 100) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
			"mod_aes67: invalid stream settings for '%s' (supported rates: 44100/48000, payload type: 96-127, packet time: integer sample count up to 20 ms)\n",
			stream->name);
		return SWITCH_STATUS_FALSE;
	}
	stream->packet_samples = stream->sample_rate * stream->packet_ms / 1000;
	width = stream->bits / 8;
	packet_bytes = stream->packet_samples * stream->channels * width;
	if (packet_bytes > AES67_MAX_PAYLOAD || 12 + packet_bytes > AES67_MAX_PACKET) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
			"mod_aes67: stream '%s' packet payload (%u bytes) exceeds safe Ethernet MTU budget\n",
			stream->name, packet_bytes);
		return SWITCH_STATUS_FALSE;
	}
	address.s_addr = inet_addr(stream->group);
	if (address.s_addr == INADDR_NONE || !IN_MULTICAST(ntohl(address.s_addr))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: '%s' is not a valid IPv4 multicast group\n", stream->group);
		return SWITCH_STATUS_FALSE;
	}
	if (stream->interface_ip[0] && inet_pton(AF_INET, stream->interface_ip, &address) != 1) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: invalid interface IPv4 address on stream '%s'\n", stream->name);
		return SWITCH_STATUS_FALSE;
	}
	if (aes67_find_stream(stream->name)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: duplicate stream name '%s'\n", stream->name);
		return SWITCH_STATUS_FALSE;
	}

	max_samples = stream->sample_rate * AES67_RING_SECONDS;
	stream->ring_capacity = max_samples;
	for (i = 0; i < stream->channels; i++) {
		stream->rx_ring[i].capacity = stream->ring_capacity;
		stream->tx_ring[i].capacity = stream->ring_capacity;
		stream->rx_ring[i].samples = switch_core_alloc(module_pool, stream->ring_capacity * sizeof(int16_t));
		stream->tx_ring[i].samples = switch_core_alloc(module_pool, stream->ring_capacity * sizeof(int16_t));
		if (!stream->rx_ring[i].samples || !stream->tx_ring[i].samples) return SWITCH_STATUS_MEMERR;
	}
	if (switch_mutex_init(&stream->mutex, SWITCH_MUTEX_NESTED, module_pool) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_GENERR;
	if (switch_sockaddr_info_get(&stream->bind_addr, NULL, SWITCH_INET, (switch_port_t)stream->port, 0, module_pool) != SWITCH_STATUS_SUCCESS ||
		switch_sockaddr_info_get(&stream->from_addr, NULL, SWITCH_INET, 0, 0, module_pool) != SWITCH_STATUS_SUCCESS ||
		switch_sockaddr_info_get(&stream->group_addr, stream->group, SWITCH_INET, (switch_port_t)stream->port, 0, module_pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: failed to resolve multicast socket addresses for '%s'\n", stream->name);
		return SWITCH_STATUS_FALSE;
	}
	if (stream->interface_ip[0] && switch_sockaddr_info_get(&stream->interface_addr, stream->interface_ip, SWITCH_INET, 0, 0, module_pool) != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;
	if (switch_socket_create(&stream->socket, AF_INET, SOCK_DGRAM, 0, module_pool) != SWITCH_STATUS_SUCCESS ||
		switch_socket_opt_set(stream->socket, SWITCH_SO_REUSEADDR, 1) != SWITCH_STATUS_SUCCESS ||
		switch_socket_timeout_set(stream->socket, 100000) != SWITCH_STATUS_SUCCESS ||
		switch_mcast_loopback(stream->socket, 0) != SWITCH_STATUS_SUCCESS ||
		switch_socket_bind(stream->socket, stream->bind_addr) != SWITCH_STATUS_SUCCESS ||
		switch_mcast_join(stream->socket, stream->group_addr, stream->interface_addr, NULL) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: failed to configure multicast socket for '%s'\n", stream->name);
		return SWITCH_STATUS_FALSE;
	}
	if (stream->interface_addr && switch_mcast_interface(stream->socket, stream->interface_addr) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: failed to set multicast TX interface for '%s'\n", stream->name);
		return SWITCH_STATUS_FALSE;
	}
	if (switch_core_timer_init(&stream->tx_timer, "soft", stream->packet_ms, stream->packet_samples, module_pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: could not initialize TX pacing timer for '%s'\n", stream->name);
		return SWITCH_STATUS_FALSE;
	}
	stream->timer_ready = SWITCH_TRUE;
	stream->tx_ssrc = (uint32_t)(switch_time_now() ^ (switch_time_now() >> 32));
	switch_atomic_set(&stream->running, 1);
	if (switch_threadattr_create(&attr, module_pool) != SWITCH_STATUS_SUCCESS) {
		switch_atomic_set(&stream->running, 0);
		return SWITCH_STATUS_GENERR;
	}
	switch_threadattr_detach_set(attr, 0);
	switch_threadattr_stacksize_set(attr, SWITCH_THREAD_STACKSIZE);
	if (switch_thread_create(&stream->rx_thread, attr, aes67_rx_worker, stream, module_pool) != SWITCH_STATUS_SUCCESS) {
		switch_atomic_set(&stream->running, 0);
		return SWITCH_STATUS_GENERR;
	}
	if (switch_thread_create(&stream->tx_thread, attr, aes67_tx_worker, stream, module_pool) != SWITCH_STATUS_SUCCESS) {
		switch_atomic_set(&stream->running, 0);
		switch_thread_join(&thread_status, stream->rx_thread);
		stream->rx_thread = NULL;
		return SWITCH_STATUS_GENERR;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
		"mod_aes67: stream '%s' %s:%u %u Hz %u ch L%u, %u ms packets\n",
		stream->name, stream->group, stream->port, stream->sample_rate,
		stream->channels, stream->bits, stream->packet_ms);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t aes67_load_config(void)
{
	char *file = "aes67.conf";
	switch_xml_t cfg, xml, streams, node;
	if (!(xml = switch_xml_open_cfg(file, &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: unable to open %s\n", file);
		return SWITCH_STATUS_TERM;
	}
	streams = switch_xml_child(cfg, "streams");
	if (!streams) {
		switch_xml_free(xml);
		return SWITCH_STATUS_SUCCESS;
	}
	for (node = switch_xml_child(streams, "stream"); node; node = node->next) {
		if (globals.stream_count >= AES67_MAX_STREAMS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: too many streams (max %u)\n", AES67_MAX_STREAMS);
			switch_xml_free(xml);
			mod_aes67_shutdown();
			return SWITCH_STATUS_FALSE;
		}
		if (aes67_configure_stream(node, &globals.streams[globals.stream_count]) != SWITCH_STATUS_SUCCESS) {
			globals.stream_count++;
			switch_xml_free(xml);
			mod_aes67_shutdown();
			return SWITCH_STATUS_TERM;
		}
		globals.stream_count++;
	}
	switch_xml_free(xml);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_on_init(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_channel_mark_answered(channel);
	switch_channel_set_state(channel, CS_EXCHANGE_MEDIA);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_on_exchange_media(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_frame_t *frame = NULL;
	while (switch_channel_ready(channel)) {
		switch_status_t status = switch_core_session_read_frame(session, &frame, SWITCH_IO_FLAG_NONE, 0);
		if (!SWITCH_READ_ACCEPTABLE(status)) break;
	}
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_on_hangup(switch_core_session_t *session)
{
	aes67_channel_t *channel = (aes67_channel_t *)switch_core_session_get_private(session);
	if (channel && channel->active) {
		aes67_stream_t *stream = channel->stream;
		switch_mutex_lock(stream->mutex);
		stream->rx_active[channel->channel] = SWITCH_FALSE;
		stream->tx_active[channel->channel] = SWITCH_FALSE;
		channel->active = SWITCH_FALSE;
		switch_mutex_unlock(stream->mutex);
		if (channel->read_timer_ready) switch_core_timer_destroy(&channel->read_timer);
		if (channel->read_codec.codec_interface) switch_core_codec_destroy(&channel->read_codec);
		if (channel->write_codec.codec_interface) switch_core_codec_destroy(&channel->write_codec);
	}
	return SWITCH_STATUS_SUCCESS;
}

static switch_state_handler_table_t aes67_state_handlers = {
	/*.on_init */ channel_on_init,
	/*.on_routing */ NULL,
	/*.on_execute */ NULL,
	/*.on_hangup */ channel_on_hangup,
	/*.on_exchange_media */ channel_on_exchange_media,
	/*.on_soft_execute */ NULL,
	/*.on_consume_media */ NULL,
	/*.on_hibernate */ NULL,
	/*.on_reset */ NULL,
	/*.on_park */ NULL,
	/*.on_reporting */ NULL,
	/*.on_destroy */ NULL
};

static switch_status_t aes67_read_frame(switch_core_session_t *session, switch_frame_t **frame,
									switch_io_flag_t flags, int stream_id)
{
	aes67_channel_t *channel = (aes67_channel_t *)switch_core_session_get_private(session);
	aes67_stream_t *stream;
	uint32_t samples, count;
	(void)flags;
	(void)stream_id;
	if (!channel || !channel->active) return SWITCH_STATUS_FALSE;
	stream = channel->stream;
	switch_core_timer_next(&channel->read_timer);
	samples = stream->sample_rate * AES67_CODEC_MS / 1000;
	switch_mutex_lock(stream->mutex);
	count = aes67_ring_read(&stream->rx_ring[channel->channel], channel->read_buffer, samples);
	switch_mutex_unlock(stream->mutex);
	if (count < samples) memset(channel->read_buffer + count, 0, (samples - count) * sizeof(int16_t));
	channel->read_frame.data = channel->read_buffer;
	channel->read_frame.datalen = samples * sizeof(int16_t);
	channel->read_frame.buflen = sizeof(channel->read_buffer);
	channel->read_frame.samples = samples;
	channel->read_frame.rate = stream->sample_rate;
	channel->read_frame.codec = &channel->read_codec;
	channel->read_frame.flags = count == 0 ? SFF_CNG : 0;
	*frame = &channel->read_frame;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t aes67_write_frame(switch_core_session_t *session, switch_frame_t *frame,
									 switch_io_flag_t flags, int stream_id)
{
	aes67_channel_t *channel = (aes67_channel_t *)switch_core_session_get_private(session);
	uint32_t samples;
	(void)flags;
	(void)stream_id;
	if (!channel || !channel->active || !frame || !frame->data) return SWITCH_STATUS_SUCCESS;
	samples = (uint32_t)(frame->datalen / sizeof(int16_t));
	if (samples > frame->samples) samples = frame->samples;
	if (samples > channel->stream->sample_rate * AES67_CODEC_MS / 1000) samples = channel->stream->sample_rate * AES67_CODEC_MS / 1000;
	switch_mutex_lock(channel->stream->mutex);
	aes67_ring_write(&channel->stream->tx_ring[channel->channel], (const int16_t *)frame->data, samples);
	switch_mutex_unlock(channel->stream->mutex);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t aes67_kill_channel(switch_core_session_t *session, int sig)
{
	if (sig == SWITCH_SIG_KILL) switch_channel_hangup(switch_core_session_get_channel(session), SWITCH_CAUSE_NORMAL_CLEARING);
	return SWITCH_STATUS_SUCCESS;
}

static switch_io_routines_t aes67_io_routines = {
	/*.outgoing_channel */ NULL,
	/*.read_frame */ aes67_read_frame,
	/*.write_frame */ aes67_write_frame,
	/*.kill_channel */ aes67_kill_channel,
	/*.send_dtmf */ NULL,
	/*.receive_message */ NULL,
	/*.receive_event */ NULL
};

static switch_call_cause_t aes67_outgoing_channel(switch_core_session_t *session,
										  switch_event_t *var_event,
										  switch_caller_profile_t *outbound_profile,
										  switch_core_session_t **new_session,
										  switch_memory_pool_t **pool,
										  switch_originate_flag_t flags,
										  switch_call_cause_t *cancel_cause)
{
	char destination[160], *separator, *channel_text, *channel_end;
	const char *uuid = var_event ? switch_event_get_header(var_event, "origination_uuid") : NULL;
	aes67_stream_t *stream;
	aes67_channel_t *channel;
	switch_core_session_t *new_session_local;
	switch_channel_t *fs_channel;
	switch_caller_profile_t *caller_profile;
	unsigned channel_number;
	unsigned long parsed_channel;
	(void)session;
	(void)cancel_cause;
	if (!outbound_profile || zstr(outbound_profile->destination_number)) return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	switch_copy_string(destination, outbound_profile->destination_number, sizeof(destination));
	if (!strncasecmp(destination, "aes67/", 6)) memmove(destination, destination + 6, strlen(destination + 6) + 1);
	separator = strchr(destination, '/');
	if (!separator) return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	*separator++ = '\0';
	channel_text = separator;
	parsed_channel = strtoul(channel_text, &channel_end, 10);
	if (!*channel_text || *channel_end || parsed_channel > AES67_MAX_CHANNELS) return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	channel_number = (unsigned)parsed_channel;
	stream = aes67_find_stream(destination);
	if (!stream || channel_number < 1 || channel_number > stream->channels) return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	channel_number--;
	if (!(new_session_local = switch_core_session_request_uuid(aes67_endpoint_interface,
		SWITCH_CALL_DIRECTION_OUTBOUND, flags, pool, uuid))) return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	switch_core_session_add_stream(new_session_local, NULL);
	channel = (aes67_channel_t *)switch_core_session_alloc(new_session_local, sizeof(*channel));
	if (!channel) {
		switch_core_session_destroy(&new_session_local);
		return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	}
	channel->stream = stream;
	channel->channel = channel_number;
	channel->session = new_session_local;
	switch_core_session_set_private(new_session_local, channel);
	fs_channel = switch_core_session_get_channel(new_session_local);
	switch_mutex_lock(stream->mutex);
	if (stream->rx_active[channel_number] || stream->tx_active[channel_number]) {
		switch_mutex_unlock(stream->mutex);
		switch_core_session_destroy(&new_session_local);
		return SWITCH_CAUSE_USER_BUSY;
	}
	stream->rx_active[channel_number] = SWITCH_TRUE;
	stream->tx_active[channel_number] = SWITCH_TRUE;
	channel->active = SWITCH_TRUE;
	switch_mutex_unlock(stream->mutex);
	if (switch_core_codec_init(&channel->read_codec, "L16", NULL, NULL, stream->sample_rate, AES67_CODEC_MS, 1,
		SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, switch_core_session_get_pool(new_session_local)) != SWITCH_STATUS_SUCCESS ||
		switch_core_codec_init(&channel->write_codec, "L16", NULL, NULL, stream->sample_rate, AES67_CODEC_MS, 1,
		SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE, NULL, switch_core_session_get_pool(new_session_local)) != SWITCH_STATUS_SUCCESS ||
		switch_core_timer_init(&channel->read_timer, "soft", AES67_CODEC_MS,
			stream->sample_rate * AES67_CODEC_MS / 1000, switch_core_session_get_pool(new_session_local)) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: failed to initialize audio codecs/timer for %s/%u\n", stream->name, channel_number + 1);
		switch_mutex_lock(stream->mutex);
		stream->rx_active[channel_number] = SWITCH_FALSE;
		stream->tx_active[channel_number] = SWITCH_FALSE;
		channel->active = SWITCH_FALSE;
		switch_mutex_unlock(stream->mutex);
		if (channel->read_codec.codec_interface) switch_core_codec_destroy(&channel->read_codec);
		if (channel->write_codec.codec_interface) switch_core_codec_destroy(&channel->write_codec);
		switch_core_session_destroy(&new_session_local);
		return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	}
	channel->read_timer_ready = SWITCH_TRUE;
	switch_core_session_set_read_codec(new_session_local, &channel->read_codec);
	switch_core_session_set_write_codec(new_session_local, &channel->write_codec);
	channel->read_frame.codec = &channel->read_codec;
	channel->read_frame.data = channel->read_buffer;
	channel->read_frame.buflen = sizeof(channel->read_buffer);
	caller_profile = switch_caller_profile_clone(new_session_local, outbound_profile);
	switch_channel_set_caller_profile(fs_channel, caller_profile);
	switch_channel_set_name(fs_channel, switch_core_session_sprintf(new_session_local, "aes67/%s/%u", stream->name, channel_number + 1));
	switch_channel_set_flag(fs_channel, CF_AUDIO);
	switch_channel_set_state(fs_channel, CS_INIT);
	*new_session = new_session_local;
	return SWITCH_CAUSE_SUCCESS;
}

SWITCH_MODULE_LOAD_FUNCTION(mod_aes67_load)
{
	switch_status_t status;
	if (switch_loadable_module_exists("mod_ptp") != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_aes67: mod_ptp must be loaded first\n");
		return SWITCH_STATUS_FALSE;
	}
	module_pool = pool;
	memset(&globals, 0, sizeof(globals));
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	aes67_endpoint_interface = switch_loadable_module_create_interface(*module_interface, SWITCH_ENDPOINT_INTERFACE);
	aes67_endpoint_interface->interface_name = "aes67";
	aes67_endpoint_interface->io_routines = &aes67_io_routines;
	aes67_endpoint_interface->state_handler = &aes67_state_handlers;
	aes67_io_routines.outgoing_channel = aes67_outgoing_channel;
	status = aes67_load_config();
	if (status != SWITCH_STATUS_SUCCESS) return status;
	if (!globals.stream_count) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "mod_aes67: no streams configured; endpoint loaded but idle\n");
		return SWITCH_STATUS_SUCCESS;
	}
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_aes67_shutdown)
{
	unsigned i;
	for (i = 0; i < globals.stream_count; i++) {
		aes67_stream_t *stream = &globals.streams[i];
		switch_status_t thread_status;
		switch_atomic_set(&stream->running, 0);
		if (stream->rx_thread) {
			switch_thread_join(&thread_status, stream->rx_thread);
			stream->rx_thread = NULL;
		}
		if (stream->tx_thread) {
			switch_thread_join(&thread_status, stream->tx_thread);
			stream->tx_thread = NULL;
		}
		if (stream->timer_ready) switch_core_timer_destroy(&stream->tx_timer);
		if (stream->socket) switch_socket_close(stream->socket);
	}
	return SWITCH_STATUS_SUCCESS;
}
