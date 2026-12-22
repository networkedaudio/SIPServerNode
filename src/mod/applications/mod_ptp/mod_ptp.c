/* SPDX-License-Identifier: MPL-1.1 */
#include <switch.h>
#include <switch_json.h>
#include "ptp_management.h"
#include <errno.h>

#ifdef WIN32
#include <windows.h>
#include <winsvc.h>
#elif defined(__linux__)
#include <sys/socket.h>
#include <sys/un.h>
#include <poll.h>
#include <unistd.h>
#endif

#define PTP_EVENT "ptp::status"
#define PTP_SYNTAX "status [json]"

typedef struct {
	ptp_data_t data;
	switch_bool_t available, have_service, service_running, have_enabled, enabled;
	switch_time_t sampled_at, sampled_mono;
	char error[256];
	char native_settings[8192];
} ptp_snapshot_t;

static struct {
	switch_mutex_t *mutex;
	switch_thread_t *thread;
	switch_atomic_t running;
	unsigned interval, timeout, domain, transport_specific, port;
	char socket_path[108];
	ptp_snapshot_t snapshot;
} globals;

SWITCH_MODULE_LOAD_FUNCTION(mod_ptp_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_ptp_shutdown);
SWITCH_MODULE_DEFINITION(mod_ptp, mod_ptp_load, mod_ptp_shutdown, NULL);

static const char *backend_name(void)
{
#ifdef WIN32
	return "w32time";
#elif defined(__linux__)
	return "linuxptp";
#else
	return "unsupported";
#endif
}

static const char *synchronization(const ptp_snapshot_t *s)
{
	if (!s->available) return "unavailable";
	if (!s->data.have_port) return "unknown";
	if (s->data.port_state == 9) return "tracking";
	if (s->data.port_state == 6) return "master";
	return "not_tracking";
}

#ifdef WIN32
static void windows_error(ptp_snapshot_t *s, const char *operation, DWORD error)
{
	snprintf(s->error, sizeof(s->error), "%s failed (Windows error %lu)", operation, (unsigned long)error);
}

static int utf8(const wchar_t *input, char *output, int size)
{
	return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, input, -1, output, size, NULL, NULL);
}

static void collect_status(ptp_snapshot_t *s)
{
	SC_HANDLE manager, service;
	SERVICE_STATUS_PROCESS status;
	DWORD needed, index;
	HKEY key;
	LONG result;
	cJSON *settings;
	char *serialized;
	manager = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
	if (!manager) { windows_error(s, "OpenSCManager", GetLastError()); return; }
	service = OpenServiceW(manager, L"W32Time", SERVICE_QUERY_STATUS);
	if (!service) {
		windows_error(s, "OpenService(W32Time)", GetLastError());
		CloseServiceHandle(manager);
		return;
	}
	if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO, (LPBYTE)&status, sizeof(status), &needed)) {
		windows_error(s, "QueryServiceStatusEx", GetLastError());
		CloseServiceHandle(service);
		CloseServiceHandle(manager);
		return;
	}
	s->have_service = SWITCH_TRUE;
	s->service_running = status.dwCurrentState == SERVICE_RUNNING;
	CloseServiceHandle(service);
	CloseServiceHandle(manager);
	result = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
		L"SYSTEM\\CurrentControlSet\\Services\\W32Time\\TimeProviders\\PtpClient", 0, KEY_READ, &key);
	if (result != ERROR_SUCCESS) { windows_error(s, "Open PtpClient registry settings", result); return; }
	settings = cJSON_CreateObject();
	switch_assert(settings);
	for (index = 0; ; index++) {
		wchar_t name[256], value[1024];
		char name_utf8[1024], value_utf8[4096];
		DWORD name_size = 256, value_size = sizeof(value), type;
		result = RegEnumValueW(key, index, name, &name_size, NULL, &type, (LPBYTE)value, &value_size);
		if (result == ERROR_NO_MORE_ITEMS) break;
		if (result != ERROR_SUCCESS) { windows_error(s, "Enumerate PtpClient settings", result); break; }
		name[name_size] = 0;
		if (!utf8(name, name_utf8, sizeof(name_utf8))) { windows_error(s, "Convert setting name", GetLastError()); break; }
		if (type == REG_DWORD && value_size == sizeof(DWORD)) {
			DWORD number;
			memcpy(&number, value, sizeof(number));
			cJSON_AddNumberToObject(settings, name_utf8, number);
			if (!strcmp(name_utf8, "Enabled")) { s->have_enabled = SWITCH_TRUE; s->enabled = number != 0; }
		} else if ((type == REG_SZ || type == REG_EXPAND_SZ) && value_size < sizeof(value) && !(value_size % sizeof(wchar_t))) {
			value[value_size / sizeof(wchar_t)] = 0;
			if (!utf8(value, value_utf8, sizeof(value_utf8))) { windows_error(s, "Convert setting value", GetLastError()); break; }
			cJSON_AddStringToObject(settings, name_utf8, value_utf8);
		} else {
			cJSON_AddItemToObject(settings, name_utf8, cJSON_CreateNull());
		}
	}
	RegCloseKey(key);
	serialized = cJSON_PrintUnformatted(settings);
	cJSON_Delete(settings);
	if (!serialized) { switch_copy_string(s->error, "Could not serialize PtpClient settings", sizeof(s->error)); return; }
	if (strlen(serialized) >= sizeof(s->native_settings)) {
		switch_copy_string(s->error, "PtpClient settings exceed status buffer", sizeof(s->error));
	} else {
		switch_copy_string(s->native_settings, serialized, sizeof(s->native_settings));
	}
	free(serialized);
	if (!s->have_enabled && !s->error[0]) switch_copy_string(s->error, "PtpClient Enabled DWORD is unavailable", sizeof(s->error));
	s->available = !s->error[0];
}
#elif defined(__linux__)
static int query_dataset(int fd, const uint8_t client[10], uint16_t sequence, uint16_t id,
	ptp_snapshot_t *s, uint8_t server_identity[8], int *have_server)
{
	uint8_t request[PTP_GET_SIZE], response[512];
	switch_time_t deadline = switch_mono_micro_time_now() + (switch_time_t)globals.timeout * 1000;
	ptp_make_get(request, client, sequence, globals.domain, globals.transport_specific, globals.port, id);
	if (send(fd, request, sizeof(request), 0) != sizeof(request)) return -1;
	while (switch_atomic_read(&globals.running)) {
		struct pollfd pfd;
		switch_time_t remaining = deadline - switch_mono_micro_time_now();
		ssize_t count;
		int result;
		if (remaining <= 0) { errno = ETIMEDOUT; return -1; }
		pfd.fd = fd; pfd.events = POLLIN; pfd.revents = 0;
		result = poll(&pfd, 1, (int)((remaining + 999) / 1000));
		if (result < 0 && errno == EINTR) continue;
		if (result < 0) return -1;
		if (!result) { errno = ETIMEDOUT; return -1; }
		if (!(pfd.revents & POLLIN)) { errno = EIO; return -1; }
		count = recv(fd, response, sizeof(response), MSG_TRUNC);
		if (count < 0 && (errno == EINTR || errno == EAGAIN)) continue;
		if (count < 0) return -1;
		if ((size_t)count > sizeof(response)) { errno = EMSGSIZE; return -1; }
		result = ptp_parse_reply(response, (size_t)count, client, sequence, globals.domain,
			globals.transport_specific, id, &s->data);
		if (result < 0) { errno = EPROTO; return -1; }
		if (!result) continue;
		if (*have_server && memcmp(server_identity, response + 20, 8)) { errno = EPROTO; return -1; }
		memcpy(server_identity, response + 20, 8);
		*have_server = 1;
		return 0;
	}
	errno = ECANCELED;
	return -1;
}

static void collect_status(ptp_snapshot_t *s)
{
	static const uint16_t ids[] = { PTP_DEFAULT_DATA_SET, PTP_CURRENT_DATA_SET, PTP_PARENT_DATA_SET,
		PTP_TIME_PROPERTIES_DATA_SET, PTP_PORT_DATA_SET };
	struct sockaddr_un local, remote;
	char directory[] = "/tmp/freeswitch-ptp-XXXXXX";
	uint8_t client[10] = { 0x46, 0x53, 0, 0, 0, 0, 0, 0, 0, 1 }, server[8];
	unsigned i;
	int fd = -1, saved_error = 0, have_server = 0, bound = 0;
	uint32_t pid = (uint32_t)getpid();
	if (!mkdtemp(directory)) { saved_error = errno; goto fail; }
	memset(&local, 0, sizeof(local));
	memset(&remote, 0, sizeof(remote));
	local.sun_family = remote.sun_family = AF_UNIX;
	snprintf(local.sun_path, sizeof(local.sun_path), "%s/client", directory);
	switch_copy_string(remote.sun_path, globals.socket_path, sizeof(remote.sun_path));
	fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0) { saved_error = errno; goto cleanup; }
	if (bind(fd, (struct sockaddr *)&local, sizeof(local))) { saved_error = errno; goto cleanup; }
	bound = 1;
	if (connect(fd, (struct sockaddr *)&remote, sizeof(remote))) { saved_error = errno; goto cleanup; }
	for (i = 0; i < 4; i++) client[4 + i] = (uint8_t)(pid >> (24 - i * 8));
	for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		if (query_dataset(fd, client, (uint16_t)(i + 1), ids[i], s, server, &have_server)) {
			saved_error = errno;
			break;
		}
	}
	if (!saved_error && s->data.port_number != globals.port) saved_error = EPROTO;
cleanup:
	if (fd >= 0) close(fd);
	if (bound && unlink(local.sun_path) && !saved_error) saved_error = errno;
	if (rmdir(directory) && !saved_error) saved_error = errno;
fail:
	if (saved_error) {
		memset(&s->data, 0, sizeof(s->data));
		snprintf(s->error, sizeof(s->error), "linuxptp GET on %s failed: %s", globals.socket_path, strerror(saved_error));
	} else {
		s->available = SWITCH_TRUE;
	}
}
#else
static void collect_status(ptp_snapshot_t *s)
{
	switch_copy_string(s->error, "PTP monitoring is supported only on Windows and Linux", sizeof(s->error));
}
#endif

static void number_or_null(cJSON *json, const char *key, int known, double value)
{
	cJSON_AddItemToObject(json, key, known ? cJSON_CreateNumber(value) : cJSON_CreateNull());
}

static void bool_or_null(cJSON *json, const char *key, int known, int value)
{
	cJSON_AddItemToObject(json, key, known ? cJSON_CreateBool(value) : cJSON_CreateNull());
}

static cJSON *snapshot_json(const ptp_snapshot_t *s)
{
	const ptp_data_t *d = &s->data;
	cJSON *json = cJSON_CreateObject();
	switch_time_t age = s->sampled_mono ? switch_mono_micro_time_now() - s->sampled_mono : 0;
	int stale = !s->sampled_mono || age > ((switch_time_t)globals.interval * 2 + 5) * 1000000;
	switch_assert(json);
	cJSON_AddStringToObject(json, "backend", backend_name());
	cJSON_AddBoolToObject(json, "available", s->available);
	cJSON_AddBoolToObject(json, "stale", stale);
	number_or_null(json, "sampled_at_unix_us", s->sampled_mono != 0, (double)s->sampled_at);
	number_or_null(json, "age_ms", s->sampled_mono != 0, (double)age / 1000);
	cJSON_AddStringToObject(json, "synchronization", stale ? "unknown" : synchronization(s));
	cJSON_AddItemToObject(json, "error", s->error[0] ? cJSON_CreateString(s->error) : cJSON_CreateNull());
	cJSON_AddItemToObject(json, "system_clock_synchronized", cJSON_CreateNull());
	cJSON_AddStringToObject(json, "limitations", "PTP port state is not proof of system-clock or audio-clock synchronization; clock discipline remains external.");
	number_or_null(json, "domain", d->have_default, d->domain);
	number_or_null(json, "port_number", d->have_port, d->port_number);
	cJSON_AddItemToObject(json, "port_state", d->have_port ? cJSON_CreateString(ptp_port_state(d->port_state)) : cJSON_CreateNull());
	cJSON_AddItemToObject(json, "clock_identity", d->have_default ? cJSON_CreateString(d->clock_identity) : cJSON_CreateNull());
	cJSON_AddItemToObject(json, "grandmaster_identity", d->have_parent ? cJSON_CreateString(d->grandmaster_identity) : cJSON_CreateNull());
	number_or_null(json, "offset_from_master_ns", d->have_current && d->have_port && d->port_state == 9, d->offset_ns);
	number_or_null(json, "mean_path_delay_ns", d->have_current && d->have_port && d->port_state == 9, d->delay_ns);
	number_or_null(json, "grandmaster_clock_class", d->have_parent, d->clock_class);
	number_or_null(json, "grandmaster_clock_accuracy", d->have_parent, d->clock_accuracy);
	number_or_null(json, "grandmaster_offset_scaled_log_variance", d->have_parent, d->variance);
	number_or_null(json, "grandmaster_priority1", d->have_parent, d->priority1);
	number_or_null(json, "grandmaster_priority2", d->have_parent, d->priority2);
	number_or_null(json, "utc_offset_seconds", d->have_time && (d->time_flags & 4), d->utc_offset);
	bool_or_null(json, "utc_offset_valid", d->have_time, d->time_flags & 4);
	bool_or_null(json, "ptp_timescale", d->have_time, d->time_flags & 8);
	bool_or_null(json, "time_traceable", d->have_time, d->time_flags & 16);
	bool_or_null(json, "frequency_traceable", d->have_time, d->time_flags & 32);
	number_or_null(json, "time_source", d->have_time, d->time_source);
	bool_or_null(json, "service_running", s->have_service, s->service_running);
	bool_or_null(json, "ptp_enabled", s->have_enabled, s->enabled);
	cJSON_AddItemToObject(json, "native_settings", s->native_settings[0] ? cJSON_Parse(s->native_settings) : cJSON_CreateNull());
	return json;
}

static void publish_change(const ptp_snapshot_t *s)
{
	switch_event_t *event;
	cJSON *json;
	char *body;
	if (switch_event_create_subclass(&event, SWITCH_EVENT_CUSTOM, PTP_EVENT) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not create status event\n");
		return;
	}
	json = snapshot_json(s);
	body = cJSON_PrintUnformatted(json);
	cJSON_Delete(json);
	if (!body) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not serialize status event\n");
		switch_event_destroy(&event);
		return;
	}
	switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "PTP-Backend", backend_name());
	switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "PTP-Synchronization", synchronization(s));
	switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "PTP-Grandmaster", s->data.have_parent ? s->data.grandmaster_identity : "unknown");
	switch_event_add_body(event, "%s", body);
	free(body);
	switch_event_fire(&event);
}

static void *SWITCH_THREAD_FUNC monitor_thread(switch_thread_t *thread, void *arg)
{
	ptp_snapshot_t previous = { 0 };
	int first = 1;
	(void)thread; (void)arg;
	while (switch_atomic_read(&globals.running)) {
		ptp_snapshot_t sample = { 0 };
		unsigned ticks;
		collect_status(&sample);
		sample.sampled_at = switch_micro_time_now();
		sample.sampled_mono = switch_mono_micro_time_now();
		if (!switch_atomic_read(&globals.running)) break;
		switch_mutex_lock(globals.mutex);
		globals.snapshot = sample;
		switch_mutex_unlock(globals.mutex);
		if (first || sample.available != previous.available || sample.service_running != previous.service_running ||
			sample.enabled != previous.enabled || sample.data.port_state != previous.data.port_state ||
			strcmp(sample.data.grandmaster_identity, previous.data.grandmaster_identity) || strcmp(sample.error, previous.error)) {
			if (sample.error[0]) switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "mod_ptp: %s\n", sample.error);
			publish_change(&sample);
		}
		previous = sample;
		first = 0;
		for (ticks = 0; ticks < globals.interval * 10 && switch_atomic_read(&globals.running); ticks++) switch_sleep(100000);
	}
	return NULL;
}

SWITCH_STANDARD_API(ptp_api)
{
	ptp_snapshot_t sample;
	cJSON *json, *item;
	char *text;
	int as_json;
	(void)session;
	if (!cmd || (strcmp(cmd, "status") && strcmp(cmd, "status json"))) {
		stream->write_function(stream, "-ERR Usage: ptp %s\n", PTP_SYNTAX);
		return SWITCH_STATUS_SUCCESS;
	}
	as_json = !strcmp(cmd, "status json");
	switch_mutex_lock(globals.mutex);
	sample = globals.snapshot;
	switch_mutex_unlock(globals.mutex);
	json = snapshot_json(&sample);
	if (as_json) {
		text = cJSON_PrintUnformatted(json);
		if (text) { stream->write_function(stream, "%s\n", text); free(text); }
		else stream->write_function(stream, "-ERR Could not serialize PTP status\n");
	} else {
		for (item = json->child; item; item = item->next) {
			text = cJSON_PrintUnformatted(item);
			if (!text) { stream->write_function(stream, "-ERR Could not serialize PTP status\n"); break; }
			stream->write_function(stream, "%s: %s\n", item->string, text);
			free(text);
		}
	}
	cJSON_Delete(json);
	return SWITCH_STATUS_SUCCESS;
}

static int parse_uint(const char *value, unsigned min, unsigned max, unsigned *out)
{
	char *end;
	unsigned long number;
	if (!value || !*value || *value < '0' || *value > '9') return 0;
	errno = 0;
	number = strtoul(value, &end, 10);
	if (errno || *end || number < min || number > max) return 0;
	*out = (unsigned)number;
	return 1;
}

static switch_status_t read_config(void)
{
	switch_xml_t xml, cfg, settings, param;
	int valid = 1;
	globals.interval = 5; globals.timeout = 200; globals.port = 1;
	switch_copy_string(globals.socket_path, "/var/run/ptp4lro", sizeof(globals.socket_path));
	xml = switch_xml_open_cfg("ptp.conf", &cfg, NULL);
	if (!xml) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not open ptp.conf\n");
		return SWITCH_STATUS_FALSE;
	}
	settings = switch_xml_child(cfg, "settings");
	for (param = settings ? switch_xml_child(settings, "param") : NULL; param; param = param->next) {
		const char *name = switch_xml_attr_soft(param, "name"), *value = switch_xml_attr_soft(param, "value");
		if (!strcmp(name, "poll-interval-seconds")) valid = parse_uint(value, 1, 60, &globals.interval);
		else if (!strcmp(name, "query-timeout-ms")) valid = parse_uint(value, 50, 1000, &globals.timeout);
		else if (!strcmp(name, "domain")) valid = parse_uint(value, 0, 255, &globals.domain);
		else if (!strcmp(name, "transport-specific")) valid = parse_uint(value, 0, 15, &globals.transport_specific);
		else if (!strcmp(name, "port-number")) valid = parse_uint(value, 1, 65534, &globals.port);
		else if (!strcmp(name, "socket-path")) {
			valid = value[0] == '/' && strlen(value) < sizeof(globals.socket_path);
			if (valid) switch_copy_string(globals.socket_path, value, sizeof(globals.socket_path));
		} else valid = 0;
		if (!valid) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: invalid configuration parameter '%s'\n", name);
			break;
		}
	}
	switch_xml_free(xml);
	return valid ? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}

SWITCH_MODULE_LOAD_FUNCTION(mod_ptp_load)
{
	switch_api_interface_t *api_interface;
	switch_threadattr_t *attr;
	memset(&globals, 0, sizeof(globals));
	if (read_config() != SWITCH_STATUS_SUCCESS) return SWITCH_STATUS_FALSE;
	if (switch_mutex_init(&globals.mutex, SWITCH_MUTEX_NESTED, pool) != SWITCH_STATUS_SUCCESS ||
		switch_threadattr_create(&attr, pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not initialize monitor synchronization\n");
		return SWITCH_STATUS_FALSE;
	}
	if (switch_threadattr_detach_set(attr, 0) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not configure joinable monitor thread\n");
		return SWITCH_STATUS_FALSE;
	}
	if (switch_event_reserve_subclass(PTP_EVENT) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not reserve status event\n");
		return SWITCH_STATUS_FALSE;
	}
	switch_copy_string(globals.snapshot.error, "No PTP sample collected yet", sizeof(globals.snapshot.error));
	switch_atomic_set(&globals.running, 1);
	if (switch_thread_create(&globals.thread, attr, monitor_thread, NULL, pool) != SWITCH_STATUS_SUCCESS) {
		switch_atomic_set(&globals.running, 0);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not start monitor thread\n");
		return SWITCH_STATUS_FALSE;
	}
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	SWITCH_ADD_API(api_interface, "ptp", "Read-only PTP status", ptp_api, PTP_SYNTAX);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_ptp_shutdown)
{
	switch_status_t status;
	switch_atomic_set(&globals.running, 0);
	if (globals.thread && switch_thread_join(&status, globals.thread) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "mod_ptp: could not join monitor thread\n");
		return SWITCH_STATUS_FALSE;
	}
	switch_event_free_subclass(PTP_EVENT);
	return SWITCH_STATUS_SUCCESS;
}
