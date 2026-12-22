/**
 * mod_ivcore.c
 *
 * FreeSWITCH endpoint module for IVC/IVP intercom protocol.
 *
 * Architecture mirrors mod_portaudio:
 *   - One ring buffer per channel direction (rx_ring / tx_ring)
 *   - A per-channel receive thread (ivp_recv_loop) writes encoded bytes
 *     into rx_ring
 *   - read_frame() drains rx_ring and hands the encoded frame to FreeSWITCH
 *   - write_frame() accepts an encoded frame from FreeSWITCH and sends
 *     it over UDP
 *
 * Dial string format:
 *   ivcore/<card-name>/<port-name>/<called_number>
 *   ivcore/<card-name>/<called_number>   -- uses first port on the card
 *   ivcore/<called_number>               -- uses card "default", first port
 *
 * Config file: $FS_ROOT/conf/autoload_configs/ivcore.conf.xml
 */

#include "mod_ivcore.h"
#include "ivp_transport.h"
#include "ivp_dpi.h"

#include <switch.h>
#include <stdlib.h>
#include <string.h>

/* =====================================================================
 * Module globals
 * ===================================================================*/

ivcore_globals_t ivcore_globals;

SWITCH_MODULE_LOAD_FUNCTION(mod_ivcore_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_ivcore_shutdown);
SWITCH_MODULE_DEFINITION(mod_ivcore, mod_ivcore_load, mod_ivcore_shutdown, NULL);
SWITCH_STANDARD_API(ivc_cmd);

/* =====================================================================
 * Card / port lookup
 * ===================================================================*/

const ivcore_card_t *ivcore_card_find(const char *name)
{
	int i;
	if (!name || !*name) name = "default";
	for (i = 0; i < ivcore_globals.card_count; i++) {
		if (!strcasecmp(ivcore_globals.cards[i].name, name))
			return &ivcore_globals.cards[i];
	}
	return NULL;
}

const ivcore_port_t *ivcore_port_find(const char *card_name, const char *port_name,
									   const ivcore_card_t **card_out)
{
	const ivcore_card_t *card = ivcore_card_find(card_name);
	int i;
	if (card_out) *card_out = card;
	if (!card) return NULL;

	if (!port_name || !*port_name)
		return (card->port_count > 0) ? &card->ports[0] : NULL;

	for (i = 0; i < card->port_count; i++) {
		if (!strcasecmp(card->ports[i].name, port_name))
			return &card->ports[i];
	}
	return NULL;
}

/* Apply card + port settings to a channel's connection params. */
static void apply_card_port(ivcore_channel_t *ch,
							 const ivcore_card_t *c, const ivcore_port_t *p)
{
	switch_copy_string(ch->params.server_ip,      c->server_ip,      sizeof(ch->params.server_ip));
	switch_copy_string(ch->params.username,       p->username,       sizeof(ch->params.username));
	switch_copy_string(ch->params.account,        p->username,       sizeof(ch->params.account));
	switch_copy_string(ch->params.password,       p->password,       sizeof(ch->params.password));
	switch_copy_string(ch->params.calling_name,   "sessiax2",        sizeof(ch->params.calling_name));
	switch_copy_string(ch->params.display_name,   p->username,       sizeof(ch->params.display_name));
	switch_copy_string(ch->params.called_context, c->context,        sizeof(ch->params.called_context));
	switch_copy_string(ch->params.encryption_key, c->encryption_key, sizeof(ch->params.encryption_key));
	switch_copy_string(ch->params.auth_key,       c->auth_key,       sizeof(ch->params.auth_key));

	if (p->device_type[0])
		switch_copy_string(ch->params.device_type, p->device_type, sizeof(ch->params.device_type));
	else
		switch_copy_string(ch->params.device_type, "lqsip",        sizeof(ch->params.device_type));

	/* Card-level TX pacing timer (mod_sofia-style "timer-name"). */
	switch_copy_string(ch->params.timer_name,
		(c->timer_name[0] ? c->timer_name : "soft"),
		sizeof(ch->params.timer_name));

	ch->params.node_mode = p->node_mode;

	ch->params.tcp_port = c->tcp_port;
	ch->params.udp_port = c->udp_port;
	ch->ptime_ms        = (uint32_t)c->ptime_ms;

	switch (c->codec) {
	case 'a':
		ch->active_codec         = IVP_CODEC_G711A;
		ch->sample_rate          = 8000;
		ch->params.codec_family  = IVP_CODEC_G711A;
		ch->params.codec_format  = IVP_CODEC_G711A;
		ch->params.sampling_rate = 8000;
		ch->params.frame_size    = 8;   /* samples */
		ch->params.frame_time    = 1;   /* ms per frame */
		ch->params.frames_per_packet = 20;
		break;
	case 'g':
		ch->active_codec         = IVP_CODEC_G722;
		ch->sample_rate          = 16000;
		ch->params.codec_family  = IVP_CODEC_G722;
		ch->params.codec_format  = IVP_CODEC_G722;
		ch->params.sampling_rate = 16000;
		/* 160 bytes / 20 ms: matches FS G.722 native delivery and fits within
		 * the matrix LAN jitter buffer (max 64 ms).  The dedicated ivp_tx_loop
		 * paces these at exactly 20 ms intervals. */
		ch->params.frame_size    = 160;
		ch->params.frame_time    = 20;
		ch->params.frames_per_packet = 1;
		break;
	case 'p':
		ch->active_codec         = IVP_CODEC_PCM;
		ch->sample_rate          = 8000;
		ch->params.codec_family  = IVP_CODEC_PCM;
		ch->params.codec_format  = IVP_CODEC_PCM;
		ch->params.sampling_rate = 8000;
		ch->params.frame_size    = 8;
		ch->params.frame_time    = 1;
		ch->params.frames_per_packet = 20;
		break;
	default: /* 'u' = G.711 µ-law */
		ch->active_codec         = IVP_CODEC_G711U;
		ch->sample_rate          = 8000;
		ch->params.codec_family  = IVP_CODEC_G711U;
		ch->params.codec_format  = IVP_CODEC_G711U;
		ch->params.sampling_rate = 8000;
		ch->params.frame_size    = 8;
		ch->params.frame_time    = 1;
		ch->params.frames_per_packet = 20;
		break;
	}

	ch->params.protection_level  = 0;
	ch->params.user_id           = 0;

	/* LQ-SIP ports on IVC cards only support G.722.  If the XML config
	 * specified anything else (or left it at the µ-law default), force
	 * G.722 here so we don't waste time advertising a codec the card
	 * will silently ignore.  Other device types keep whatever the XML
	 * said. */
	if (!strcasecmp(ch->params.device_type, "lqsip") &&
		ch->active_codec != IVP_CODEC_G722) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
			"mod_ivcore: card '%s' port '%s' is LQ-SIP — forcing codec to G.722\n",
			c->name, p->name);
		ch->active_codec         = IVP_CODEC_G722;
		ch->sample_rate          = 16000;
		ch->params.codec_family  = IVP_CODEC_G722;
		ch->params.codec_format  = IVP_CODEC_G722;
		ch->params.sampling_rate = 16000;
		ch->params.frame_size    = 160;
		ch->params.frame_time    = 20;
		ch->params.frames_per_packet = 1;
	}

	/* ptime used for the FreeSWITCH codec init must match the IVP packet
	 * cadence (frame_time * frames_per_packet). */
	ch->ptime_ms = (uint32_t)(ch->params.frame_time * ch->params.frames_per_packet);
	if (ch->ptime_ms == 0) ch->ptime_ms = (uint32_t)c->ptime_ms;

	/* Derive the IVP media key (lowercase hex MD5 of username||password)
	 * if the card config did not provide one explicitly.  This is the
	 * value the IVC card validates against; an empty/wrong value causes
	 * the card to silently drop the NEW frame (no ACCEPT, no REJECT). */
	if (!ch->params.encryption_key[0] && p->password[0]) {
		char hash_input[256];
		char hash_out[SWITCH_MD5_DIGEST_STRING_SIZE];
		int  ulen = (int)strlen(p->username);
		int  plen = (int)strlen(p->password);
		if (ulen + plen <= (int)sizeof(hash_input)) {
			memcpy(hash_input,        p->username, (size_t)ulen);
			memcpy(hash_input + ulen, p->password, (size_t)plen);
			if (switch_md5_string(hash_out, (const void *)hash_input,
								   (switch_size_t)(ulen + plen)) == SWITCH_STATUS_SUCCESS) {
				switch_copy_string(ch->params.encryption_key, hash_out,
								   sizeof(ch->params.encryption_key));
				if (!ch->params.auth_key[0]) {
					switch_copy_string(ch->params.auth_key, hash_out,
									   sizeof(ch->params.auth_key));
				}
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
					"mod_ivcore: derived media key for port '%s' user '%s'\n",
					p->name, p->username);
			}
		}
	}
}

static void ivcore_channel_init(ivcore_channel_t *ch,
								switch_core_session_t *session,
								const ivcore_card_t *card,
								const ivcore_port_t *port)
{
	/* ch must be zeroed by the caller */
	ch->session  = session;
	ch->channel  = switch_core_session_get_channel(session);
	ch->tcp_sock = IVCORE_INVALID_SOCKET;
	ch->udp_sock = IVCORE_INVALID_SOCKET;
	ch->running  = SWITCH_FALSE;

	ring_reset(&ch->rx_ring);

	switch_copy_string(ch->params.version_string, "3.0.0", sizeof(ch->params.version_string));

	if (card && port) {
		apply_card_port(ch, card, port);
	} else {
		switch_copy_string(ch->params.server_ip,      "127.0.0.1", sizeof(ch->params.server_ip));
		switch_copy_string(ch->params.called_context, "default",   sizeof(ch->params.called_context));
		switch_copy_string(ch->params.calling_name,   "sessiax2",  sizeof(ch->params.calling_name));
		switch_copy_string(ch->params.device_type,    "lqsip",     sizeof(ch->params.device_type));
		switch_copy_string(		ch->params.timer_name,     "soft",      sizeof(ch->params.timer_name));
		ch->params.node_mode         = SWITCH_FALSE;
		ch->params.tcp_port          = IVC_TCP_PORT;
		ch->params.udp_port          = IVC_UDP_PORT;
		ch->active_codec             = IVP_CODEC_G722;
		ch->sample_rate              = 16000;
		ch->params.codec_family      = IVP_CODEC_G722;
		ch->params.codec_format      = IVP_CODEC_G722;
		ch->params.sampling_rate     = 16000;
		ch->params.frame_size        = 160;
		ch->params.frame_time        = 20;
		ch->params.frames_per_packet = 1;
		ch->ptime_ms                 = 20;
	}
}

ivcore_channel_t *ivcore_channel_alloc(switch_core_session_t *session,
										const ivcore_card_t *card,
										const ivcore_port_t *port)
{
	ivcore_channel_t *ch = (ivcore_channel_t *)
		switch_core_session_alloc(session, sizeof(*ch));
	if (!ch) return NULL;

	/* switch_core_session_alloc already zeroes the memory — no memset needed */
	ivcore_channel_init(ch, session, card, port);
	return ch;
}

void ivcore_channel_free(ivcore_channel_t *ch)
{
	int i;
	if (!ch) return;
	ch->running = SWITCH_FALSE;

	if (ch->rx_thread) {
		switch_status_t st;
		switch_thread_join(&st, ch->rx_thread);
		ch->rx_thread = NULL;
	}

	ivp_transport_close(ch);

	switch_mutex_lock(ivcore_globals.mutex);
	for (i = 0; i < MAX_IVC_CHANNELS; i++) {
		if (ivcore_globals.channels[i] == ch) {
			ivcore_globals.channels[i] = NULL;
			ivcore_globals.channel_count--;
			break;
		}
	}
	switch_mutex_unlock(ivcore_globals.mutex);
}

/* =====================================================================
 * Codec setup — shared by outbound and autoconnect paths
 * ===================================================================*/

static switch_status_t ivcore_setup_codecs(switch_core_session_t *session,
                                            ivcore_channel_t *ch)
{
    const char *codec_name;
    int rate;
    int codec_ms;

    switch (ch->active_codec) {
    case IVP_CODEC_G711A: codec_name = "PCMA"; rate = 8000;  break;
    /* G.722 is registered in FreeSWITCH at the legacy RTP clock rate of
     * 8000 Hz even though it actually samples at 16 kHz. */
    case IVP_CODEC_G722:  codec_name = "G722"; rate = 8000;  break;
    case IVP_CODEC_PCM:   codec_name = "L16";  rate = 8000;  break;
    default:              codec_name = "PCMU"; rate = 8000;  break;
    }

    /* Fixed 20 ms — matches the IVP wire cadence exactly (160 bytes/frame for
     * G.722, 160 bytes/frame for G.711).  write_frame therefore delivers one
     * complete IVP packet per callback with no accumulation needed.
     *
     * G.722 NOTE: FreeSWITCH (following RFC 3551) registers G.722 at 8000 Hz
     * even though the codec internally runs at 16 kHz.  read_frame must
     * therefore set .rate=8000 and .samples=160 (not 16000/320) so that the
     * media core does not treat each 20 ms frame as a 10 ms frame and run the
     * audio at double speed on the bridged leg. */
    codec_ms = 20;
    if (switch_core_codec_init(&ch->read_codec, codec_name, NULL,
            NULL, rate, codec_ms, 1,
            SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
            NULL, switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
            "mod_ivcore: read codec init failed for %s at 20 ms\n", codec_name);
        return SWITCH_STATUS_FALSE;
    }

    if (switch_core_codec_init(&ch->write_codec, codec_name, NULL,
            NULL, rate, codec_ms, 1,
            SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE,
            NULL, switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
            "mod_ivcore: write codec init failed for %s at 20 ms\n", codec_name);
        switch_core_codec_destroy(&ch->read_codec);
        return SWITCH_STATUS_FALSE;
    }

    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
        "mod_ivcore: codec %s initialized at 20 ms (%d bytes/frame)\n",
        codec_name, codec_ms * 8);

    switch_core_session_set_read_codec(session,  &ch->read_codec);
    switch_core_session_set_write_codec(session, &ch->write_codec);

    /* TX pacer — mirrors mod_sofia's <param name="timer-name"> behaviour.
     * "none" disables pacing entirely (channel_write_frame sends as fast as
     * FreeSWITCH delivers).  "soft" (default) gates each write to the
     * negotiated ptime, eliminating the "hurried/distorted" symptom for
     * tone_stream / playback sources that have no read-leg back-pressure.
     * Any other value is passed through to switch_core_timer_init() so the
     * full set of installed FreeSWITCH timer modules can be selected. */
    if (!ch->write_timer_inited) {
        const char *tname = ch->params.timer_name[0] ? ch->params.timer_name : "soft";
        if (!strcasecmp(tname, "none")) {
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
                "mod_ivcore: TX pacing disabled (timer-name=none)\n");
        } else {
            int samples_per_tick = (rate / 1000) * codec_ms;  /* 8000/1000 × 20 = 160 */
            if (switch_core_timer_init(&ch->write_timer, tname, codec_ms,
                    samples_per_tick,
                    switch_core_session_get_pool(session)) == SWITCH_STATUS_SUCCESS) {
                ch->write_timer_inited = SWITCH_TRUE;
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
                    "mod_ivcore: TX pacer '%s' init at %d ms / %d samples\n",
                    tname, codec_ms, samples_per_tick);
            } else {
                switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
                    "mod_ivcore: TX pacer '%s' init failed — falling back to unpaced\n",
                    tname);
            }
        }
    }

    return SWITCH_STATUS_SUCCESS;
}

/* =====================================================================
 * Dial string parser
 * ===================================================================*/

static switch_bool_t parse_dialstring(ivcore_channel_t *ch, const char *dest)
{
	char tmp[256];
	const char *card_name;
	const char *port_name;
	const char *called;
	char *slash1;
	char *slash2;
	const ivcore_card_t *card = NULL;
	const ivcore_port_t *port;

	switch_copy_string(tmp, dest, sizeof(tmp));

	card_name = "default";
	port_name = NULL;
	called    = tmp;

	slash1 = strchr(tmp, '/');
	if (slash1) {
		*slash1   = '\0';
		card_name = tmp;
		called    = slash1 + 1;

		slash2 = strchr(slash1 + 1, '/');
		if (slash2) {
			*slash2   = '\0';
			port_name = slash1 + 1;
			called    = slash2 + 1;
		}
	}

	port = ivcore_port_find(card_name, port_name, &card);

	if (!card) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
			"mod_ivcore: card '%s' not found, using defaults\n", card_name);
	} else if (!port) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
			"mod_ivcore: card '%s' has no port '%s', using defaults\n",
			card_name, port_name ? port_name : "(first)");
	} else {
		apply_card_port(ch, card, port);
	}

	switch_copy_string(ch->params.called_number, called, sizeof(ch->params.called_number));
	return SWITCH_TRUE;
}

/* =====================================================================
 * FreeSWITCH I/O routines
 * ===================================================================*/

static switch_call_cause_t channel_outgoing_channel(
	switch_core_session_t *session,
	switch_event_t *var_event,
	switch_caller_profile_t *outbound_profile,
	switch_core_session_t **new_session,
	switch_memory_pool_t **pool,
	switch_originate_flag_t flags,
	switch_call_cause_t *cancel_cause)
{
	switch_call_cause_t cause = SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	switch_core_session_t *nsession = NULL;
	ivcore_channel_t *ch;
	int i;

	(void)session;
	(void)cancel_cause;

	if (!(nsession = switch_core_session_request_uuid(
			  ivcore_globals.endpoint_interface,
			  SWITCH_CALL_DIRECTION_OUTBOUND,
			  flags, pool,
			  switch_event_get_header(var_event, "origination_uuid")))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
			"mod_ivcore: session request failed\n");
		goto fail;
	}

	ch = ivcore_channel_alloc(nsession, NULL, NULL);
	if (!ch) goto fail;

	switch_core_session_set_private(nsession, ch);

	if (outbound_profile && outbound_profile->destination_number) {
		parse_dialstring(ch, outbound_profile->destination_number);
	}

	if (ivcore_setup_codecs(nsession, ch) != SWITCH_STATUS_SUCCESS) {
		goto fail;
	}

	{
		switch_caller_profile_t *caller_profile =
			switch_caller_profile_clone(nsession, outbound_profile);
		switch_channel_set_caller_profile(ch->channel, caller_profile);
	}

	switch_channel_set_name(ch->channel, "ivcore");
	switch_channel_set_flag(ch->channel, CF_AUDIO);

	switch_mutex_lock(ivcore_globals.mutex);
	for (i = 0; i < MAX_IVC_CHANNELS; i++) {
		if (!ivcore_globals.channels[i]) {
			ivcore_globals.channels[i] = ch;
			ivcore_globals.channel_count++;
			break;
		}
	}
	switch_mutex_unlock(ivcore_globals.mutex);

	if (ivp_udp_open(ch) != SWITCH_STATUS_SUCCESS) {
		cause = SWITCH_CAUSE_NETWORK_OUT_OF_ORDER;
		goto fail;
	}
	if (ivp_tcp_login(ch) != SWITCH_STATUS_SUCCESS) {
		cause = SWITCH_CAUSE_NETWORK_OUT_OF_ORDER;
		goto fail;
	}

	/* Start recv thread BEFORE sending NEW. */
	ch->running = SWITCH_TRUE;
	{
		switch_threadattr_t *tattr;
		switch_threadattr_create(&tattr, switch_core_session_get_pool(nsession));
		switch_threadattr_detach_set(tattr, 0);
		switch_thread_create(&ch->rx_thread, tattr, ivp_recv_loop, ch,
							 switch_core_session_get_pool(nsession));
	}

	if (ivp_send_new(ch) != SWITCH_STATUS_SUCCESS) {
		ch->running = SWITCH_FALSE;
		cause = SWITCH_CAUSE_NETWORK_OUT_OF_ORDER;
		goto fail;
	}

	switch_channel_mark_pre_answered(ch->channel);
	switch_channel_set_state(ch->channel, CS_INIT);
	*new_session = nsession;
	cause = SWITCH_CAUSE_SUCCESS;
	return cause;

fail:
	if (nsession) {
		switch_core_session_destroy(&nsession);
	}
	return cause;
}

static switch_status_t channel_read_frame(switch_core_session_t *session,
										   switch_frame_t **frame,
										   switch_io_flag_t flags,
										   int stream_id)
{
	uint32_t frame_bytes;
	uint32_t avail;
	ivcore_channel_t *ch = (ivcore_channel_t *)
		switch_core_session_get_private(session);
	/* A call leg reads the standing link's audio; a legacy channel is its own link. */
	ivcore_channel_t *lk = (ch && ch->link) ? ch->link : ch;

	(void)flags;
	(void)stream_id;

	if (!ch || ch->call_state == IVC_STATE_HANGUP ||
		lk->call_state == IVC_STATE_HANGUP || lk->running != SWITCH_TRUE)
		return SWITCH_STATUS_FALSE;

	/* While waiting for ACCEPT, yield one frame interval and return CNG. */
	if (lk->call_state == IVC_STATE_CONNECTING) {
		switch_yield(20 * 1000);
		memset(ch->read_frame_data, 0, 160);
		ch->read_frame.data    = ch->read_frame_data;
		ch->read_frame.datalen = 160;
		ch->read_frame.buflen  = (uint32_t)sizeof(ch->read_frame_data);
		ch->read_frame.samples = 160;   /* G.722: 20 ms × 8 kHz RTP clock (RFC 3551) */
		ch->read_frame.rate    = 8000;
		ch->read_frame.codec   = &ch->read_codec;
		ch->read_frame.flags   = SFF_CNG;
		*frame = &ch->read_frame;
		return SWITCH_STATUS_SUCCESS;
	}

	/* Fixed 160 bytes / 20 ms / 320 samples — matches the negotiated
	 * G.722 provisioning (frameSize=160, frameTime=20, fpp=1). */
	frame_bytes = 160;

	avail = ring_available(&lk->rx_ring);
	if (avail >= frame_bytes) {
		ring_read(&lk->rx_ring, ch->read_frame_data, frame_bytes);
		ch->read_frame.flags = 0;
	} else {
		/* No packet ready yet — yield one frame interval and send CNG. */
		switch_yield(20 * 1000);
		memset(ch->read_frame_data, 0, frame_bytes);
		ch->read_frame.flags = SFF_CNG;
	}

	ch->read_frame.data    = ch->read_frame_data;
	ch->read_frame.datalen = frame_bytes;
	ch->read_frame.buflen  = (uint32_t)sizeof(ch->read_frame_data);
	ch->read_frame.samples = 160;   /* G.722: 20 ms × 8 kHz RTP clock (RFC 3551) */
	ch->read_frame.rate    = 8000;
	ch->read_frame.codec   = &ch->read_codec;

	*frame = &ch->read_frame;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_write_frame(switch_core_session_t *session,
											switch_frame_t *frame,
											switch_io_flag_t flags,
											int stream_id)
{
	ivcore_channel_t *ch = (ivcore_channel_t *)
		switch_core_session_get_private(session);
	ivcore_channel_t *lk = (ch && ch->link) ? ch->link : ch;

	(void)flags;
	(void)stream_id;

	if (!ch || lk->call_state != IVC_STATE_UP || lk->running != SWITCH_TRUE)
		return SWITCH_STATUS_SUCCESS;

	/* Skip comfort-noise/silence marker frames — they are FS-internal
	 * placeholders and must not be forwarded as real G.722 audio. */
	if (frame->flags & SFF_CNG)
		return SWITCH_STATUS_SUCCESS;

	/* Pace to the negotiated 20 ms wire cadence.  Without this, sources
	 * like tone_stream/playback (no read-leg back-pressure) blast frames
	 * back-to-back and the matrix renders them "hurried/distorted".
	 *
	 * When `ivc debug on`, capture three numbers per write:
	 *   arr_us   = wall-clock between this write_frame and the previous one
	 *              BEFORE the pacer runs.  Small (<5 ms) means FS is firing
	 *              writes back-to-back — exactly the "hurried" symptom.
	 *   sleep_us = how long switch_core_timer_next() actually blocked.
	 *              Should be ≈ (ptime - arr_us) when FS is too fast, ≈0 when
	 *              FS is already paced upstream (e.g. bridged RTP).
	 *   datalen / call_state / codec — sanity context.
	 *
	 * Aggregated min/avg/max for arr & sleep are dumped once per second so the
	 * log isn't drowned at 50 frames/s. */
	{
		switch_bool_t dbg = (ivcore_globals.debug == SWITCH_TRUE) ? SWITCH_TRUE : SWITCH_FALSE;
		switch_time_t entry_us = dbg ? switch_micro_time_now() : 0;
		switch_time_t after_pace_us;
		uint32_t arr_us = 0;
		uint32_t sleep_us = 0;

		if (dbg && ch->tx_dbg_last_entry_us != 0) {
			arr_us = (uint32_t)(entry_us - ch->tx_dbg_last_entry_us);
		}
		if (dbg) {
			ch->tx_dbg_last_entry_us = entry_us;
		}

		if (ch->write_timer_inited) {
			switch_core_timer_next(&ch->write_timer);
		}

		if (dbg) {
			after_pace_us = switch_micro_time_now();
			sleep_us = (uint32_t)(after_pace_us - entry_us);

			/* Update rolling stats. */
			if (ch->tx_dbg_frames == 0) {
				ch->tx_dbg_arr_min_us   = arr_us;
				ch->tx_dbg_arr_max_us   = arr_us;
				ch->tx_dbg_sleep_min_us = sleep_us;
				ch->tx_dbg_sleep_max_us = sleep_us;
				ch->tx_dbg_arr_sum_us   = 0;
				ch->tx_dbg_sleep_sum_us = 0;
				ch->tx_dbg_last_log_us  = after_pace_us;
			} else {
				if (arr_us   < ch->tx_dbg_arr_min_us)   ch->tx_dbg_arr_min_us   = arr_us;
				if (arr_us   > ch->tx_dbg_arr_max_us)   ch->tx_dbg_arr_max_us   = arr_us;
				if (sleep_us < ch->tx_dbg_sleep_min_us) ch->tx_dbg_sleep_min_us = sleep_us;
				if (sleep_us > ch->tx_dbg_sleep_max_us) ch->tx_dbg_sleep_max_us = sleep_us;
			}
			ch->tx_dbg_arr_sum_us   += arr_us;
			ch->tx_dbg_sleep_sum_us += sleep_us;
			ch->tx_dbg_frames++;

			/* Per-frame trace (DEBUG level so it's only seen when both
			 * `ivc debug on` AND the FS log level is at DEBUG). */
			IVC_LOG_DEBUG("mod_ivcore: TX pacer frame#%u arr=%u us sleep=%u us "
				"datalen=%u flags=0x%X\n",
				(unsigned)ch->tx_dbg_frames,
				(unsigned)arr_us, (unsigned)sleep_us,
				(unsigned)frame->datalen, (unsigned)frame->flags);

			/* Once-per-second summary at INFO level so it shows up in the
			 * normal log without spamming. */
			if (after_pace_us - ch->tx_dbg_last_log_us >= 1000000) {
				uint32_t n = ch->tx_dbg_frames;
				uint32_t arr_avg   = (uint32_t)(ch->tx_dbg_arr_sum_us   / (n ? n : 1));
				uint32_t sleep_avg = (uint32_t)(ch->tx_dbg_sleep_sum_us / (n ? n : 1));
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					"mod_ivcore: TX pacer 1s stats  frames=%u  "
					"arr min/avg/max=%u/%u/%u us  "
					"sleep min/avg/max=%u/%u/%u us  "
					"timer=%s\n",
					(unsigned)n,
					(unsigned)ch->tx_dbg_arr_min_us, (unsigned)arr_avg, (unsigned)ch->tx_dbg_arr_max_us,
					(unsigned)ch->tx_dbg_sleep_min_us, (unsigned)sleep_avg, (unsigned)ch->tx_dbg_sleep_max_us,
					ch->write_timer_inited ? (ch->params.timer_name[0] ? ch->params.timer_name : "soft") : "none");
				ch->tx_dbg_frames      = 0;
				ch->tx_dbg_last_log_us = after_pace_us;
			}
		}
	}

	if (frame->datalen > 0) {
		static uint32_t s_write_count = 0;
		if (s_write_count < 20) {
			/* Full diagnostic on first 20 frames: show flags, size, rate,
			 * and a hex dump of the first 32 bytes so we can verify the
			 * codec bytes look like G.722 (not PCM, not silence, not junk). */
			char hexbuf[128] = {0};
			const uint8_t *d = (const uint8_t *)frame->data;
			uint32_t dump = frame->datalen < 32 ? frame->datalen : 32;
			uint32_t hi;
			for (hi = 0; hi < dump; hi++)
				switch_snprintf(hexbuf + hi * 3, sizeof(hexbuf) - hi * 3,
					"%02X ", d[hi]);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
				"mod_ivcore: TX #%u datalen=%u samples=%u rate=%u flags=0x%X "
				"codec_impl=%s  [%s...]\n",
				(unsigned)s_write_count,
				(unsigned)frame->datalen,
				(unsigned)frame->samples,
				(unsigned)frame->rate,
				(unsigned)frame->flags,
				ch->write_codec.implementation
					? ch->write_codec.implementation->iananame : "?",
				hexbuf);
		} else if ((s_write_count % 200) == 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
				"mod_ivcore: TX #%u datalen=%u samples=%u rate=%u flags=0x%X\n",
				(unsigned)s_write_count, (unsigned)frame->datalen,
				(unsigned)frame->samples, (unsigned)frame->rate,
				(unsigned)frame->flags);
		}
		s_write_count++;

		/* FS is initialised at 20 ms so write_frame always delivers exactly
		 * 160 bytes — one complete IVP packet.  Send it directly. */
		ch->last_write_us = switch_micro_time_now();
		lk->last_write_us = ch->last_write_us;
		ivp_send_media(lk, (const uint8_t *)frame->data, (int)frame->datalen);
	}

	return SWITCH_STATUS_SUCCESS;
}

#define IVP_AUTOCONNECT_RETRY_DEFAULT_MS 10000

/* Forward declarations — defined after the config loader. */
static void spawn_autoconnect_session(int ci, int pi);
static void schedule_autoconnect_retry(int ci, int pi);
static void schedule_autoconnect_respawn(int ci, int pi);

void ivcore_call_hangup(ivcore_channel_t *ch, switch_call_cause_t cause)
{
	char uuid[SWITCH_UUID_FORMATTED_LENGTH + 1];
	switch_core_session_t *cs;

	if (!ch) return;

	if (!ch->is_autoconnect) {
		if (ch->session)
			switch_channel_hangup(switch_core_session_get_channel(ch->session), cause);
		return;
	}

	switch_mutex_lock(ivcore_globals.mutex);
	switch_copy_string(uuid, ch->call_uuid, sizeof(uuid));
	switch_mutex_unlock(ivcore_globals.mutex);

	if (!uuid[0]) return;

	if ((cs = switch_core_session_locate(uuid))) {
		switch_channel_hangup(switch_core_session_get_channel(cs), cause);
		switch_core_session_rwunlock(cs);
	}
}

/* Tell the matrix the call is over.  Signal BEFORE any IVP HANGUP: the IVC
 * card stops forwarding Data frames once it processes a HANGUP, so the 0x93
 * KeyStatusUpdate must go out first or CPUApp never sees it.
 *
 * Sends the panel-initiated 0xF4 disconnect request whenever dpi_state
 * indicates a telephony-active state, which clears CPUApp's dial buffer.
 * We send the panel-request form [0xF4][reason], NOT the reply form
 * [0xF4][success] — the latter is only processed by CPUApp when it
 * originated the disconnect. */
static void ivcore_signal_call_end(ivcore_channel_t *lk)
{
	if (!lk || !lk->dpi_send_cb) return;

	if (lk->dpi_state == (uint8_t)IVP_SIP_STATE_CONNECTED_OUT ||
		lk->dpi_state == (uint8_t)IVP_SIP_STATE_CONNECTING_OUT) {
		ivp_dpi_send_key_status_update(lk, /*press*/  1, lk->dpi_send_cb);
		ivp_dpi_send_key_status_update(lk, /*release*/0, lk->dpi_send_cb);
	}
	if (lk->dpi_state != (uint8_t)IVP_SIP_STATE_ON_HOOK) {
		ivp_dpi_send_disconnect_reply(lk,
			(uint8_t)IVP_SIP_REASON_LOCAL_END,
			lk->dpi_send_cb);
	}
}

static switch_status_t channel_on_hangup(switch_core_session_t *session)
{
	/* channel_on_hangup runs in the session's own thread (CS_HANGUP state handler).
	 * ivcore_channel_free() joins rx_thread before returning, so the recv loop
	 * will not outlive the session — no rwunlock needed here. */
	ivcore_channel_t *ch = (ivcore_channel_t *)
		switch_core_session_get_private(session);
	switch_bool_t respawn = SWITCH_FALSE;
	int respawn_ci = 0, respawn_pi = 0;
	int wait;

	if (!ch) return SWITCH_STATUS_SUCCESS;

	if (ch->link) {
		/* Call leg: the IVP link stays up; only signal the end of the call
		 * over DPI (0x93 key 0 + 0xF4) so the port returns to idle. */
		ivcore_channel_t *lk = ch->link;

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
			"mod_ivcore: call hangup (IVP link stays up)\n");

		ivcore_signal_call_end(lk);

		switch_mutex_lock(ivcore_globals.mutex);
		if (!strcmp(lk->call_uuid, switch_core_session_get_uuid(session)))
			lk->call_uuid[0] = '\0';
		switch_mutex_unlock(ivcore_globals.mutex);
		ch->link = NULL;

		switch_core_codec_destroy(&ch->read_codec);
		switch_core_codec_destroy(&ch->write_codec);
		if (ch->write_timer_inited) {
			switch_core_timer_destroy(&ch->write_timer);
			ch->write_timer_inited = SWITCH_FALSE;
		}
		return SWITCH_STATUS_SUCCESS;
	}

	/* The standing link itself is going away (card HANGUP/REJECT, no ACCEPT,
	 * shutdown).  Respawn it so the matrix can still reach this port. */
	respawn    = (ch->is_autoconnect == SWITCH_TRUE);
	respawn_ci = ch->autoconnect_card_idx;
	respawn_pi = ch->autoconnect_port_idx;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
		"mod_ivcore: channel hangup\n");

	/* End any call riding on this link and let it finish signalling over
	 * DPI before the socket goes away (bounded wait). */
	if (ch->is_autoconnect) {
		ivcore_call_hangup(ch, SWITCH_CAUSE_NETWORK_OUT_OF_ORDER);
		for (wait = 0; wait < 100 && ch->call_uuid[0]; wait++)
			switch_yield(20000);
	}

	ivcore_signal_call_end(ch);
	ivp_node_tracks_destroy(ch);

	if (ch->call_state == IVC_STATE_UP || ch->call_state == IVC_STATE_CONNECTING)
		ivp_send_hangup(ch);

	ivcore_channel_free(ch);

	switch_core_codec_destroy(&ch->read_codec);
	switch_core_codec_destroy(&ch->write_codec);

	if (ch->write_timer_inited) {
		switch_core_timer_destroy(&ch->write_timer);
		ch->write_timer_inited = SWITCH_FALSE;
	}

	if (respawn) {
		/* The struct outlives the session; drop the dangling session pointers. */
		ch->session = NULL;
		ch->channel = NULL;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
			"mod_ivcore: IVP link lost, respawning autoconnect session (card=%d port=%d)\n",
			respawn_ci, respawn_pi);
		schedule_autoconnect_respawn(respawn_ci, respawn_pi);
	}

	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_on_init(switch_core_session_t *session)
{
	switch_channel_t *chan = switch_core_session_get_channel(session);
	ivcore_channel_t *ch = (ivcore_channel_t *)switch_core_session_get_private(session);

	/* A call leg goes straight to the dialplan.  The standing IVP link has no
	 * dialplan to run: it idles in CS_EXCHANGE_MEDIA for the life of the
	 * connection and spawns a call leg whenever the matrix sends 0xF1. */
	if (ch && ch->link)
		switch_channel_set_state(chan, CS_ROUTING);
	else
		switch_channel_set_state(chan, CS_EXCHANGE_MEDIA);
	return SWITCH_STATUS_SUCCESS;
}

/* Create the per-call session for a 0xF1 DialOut on a standing link.  The
 * session runs the dialplan; the IVP/HDLC/DPI link is never torn down when
 * it ends. */
static switch_bool_t ivcore_start_call(ivcore_channel_t *lk, const char *dest)
{
	switch_core_session_t *cs;
	switch_channel_t *cc;
	ivcore_channel_t *cch;
	switch_caller_profile_t *cp;
	const ivcore_card_t *card = &ivcore_globals.cards[lk->autoconnect_card_idx];
	const ivcore_port_t *port = &card->ports[lk->autoconnect_port_idx];
	const char *context = lk->params.called_context[0] ? lk->params.called_context : "default";
	char name[64];

	if (!(cs = switch_core_session_request(ivcore_globals.endpoint_interface,
										   SWITCH_CALL_DIRECTION_INBOUND,
										   SOF_NONE, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
			"mod_ivcore: call session request failed\n");
		return SWITCH_FALSE;
	}

	cch = ivcore_channel_alloc(cs, NULL, NULL);
	if (!cch) {
		switch_core_session_destroy(&cs);
		return SWITCH_FALSE;
	}
	switch_core_session_set_private(cs, cch);

	cch->link        = lk;
	cch->params      = lk->params;
	cch->active_codec = lk->active_codec;
	cch->sample_rate = lk->sample_rate;
	cch->ptime_ms    = lk->ptime_ms;
	switch_copy_string(cch->params.called_number, dest, sizeof(cch->params.called_number));

	cc = cch->channel;
	snprintf(name, sizeof(name), "ivcore/%s", port->username);
	switch_channel_set_name(cc, name);
	switch_channel_set_flag(cc, CF_AUDIO);

	cp = switch_caller_profile_new(switch_core_session_get_pool(cs),
		"ivcore", "XML", port->username, port->username,
		NULL, NULL, NULL, NULL, "mod_ivcore", context, dest);
	switch_channel_set_caller_profile(cc, cp);

	if (ivcore_setup_codecs(cs, cch) != SWITCH_STATUS_SUCCESS) {
		cch->link = NULL;
		switch_core_session_destroy(&cs);
		return SWITCH_FALSE;
	}

	switch_mutex_lock(ivcore_globals.mutex);
	switch_copy_string(lk->call_uuid, switch_core_session_get_uuid(cs), sizeof(lk->call_uuid));
	switch_mutex_unlock(ivcore_globals.mutex);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
		"mod_ivcore: DPI dial -> new call session dest='%s' dialplan='XML' context='%s'\n",
		dest, context);

	switch_channel_mark_pre_answered(cc);
	switch_channel_set_state(cc, CS_INIT);
	if (switch_core_session_thread_launch(cs) != SWITCH_STATUS_SUCCESS) {
		switch_mutex_lock(ivcore_globals.mutex);
		lk->call_uuid[0] = '\0';
		switch_mutex_unlock(ivcore_globals.mutex);
		cch->link = NULL;
		switch_core_session_destroy(&cs);
		return SWITCH_FALSE;
	}
	return SWITCH_TRUE;
}

static switch_status_t channel_on_exchange_media(switch_core_session_t *session)
{
	switch_channel_t *chan = switch_core_session_get_channel(session);
	ivcore_channel_t *ch = (ivcore_channel_t *)switch_core_session_get_private(session);
	uint8_t scratch[512];

	/* Call legs are driven by the core's standard media handling. */
	if (!ch || ch->link)
		return SWITCH_STATUS_SUCCESS;

	/* The standing IVP link idles here for the lifetime of the connection.
	 * Without this loop the session thread falls through to CS_HANGUP
	 * immediately, causing channel_kill_channel to fire and stop the
	 * recv thread before any ACCEPT can arrive from the IVC card.
	 *
	 * When the matrix sends a 0xF1 DialOut, ivp_dpi.c sets
	 * ch->dpi_dial_pending and leaves the number in ch->dpi_dial_buffer.
	 * We start a separate call session for the dialplan; the link (TCP,
	 * UDP, HDLC, DPI state) stays up across calls, as on the LQ panel. */
	while (switch_channel_ready(chan) && ch->running == SWITCH_TRUE) {
		if (ch->dpi_dial_pending && ch->dpi_dial_buffer[0] && !ch->call_uuid[0]) {
			char dest[sizeof(ch->dpi_dial_buffer)];
			switch_copy_string(dest, ch->dpi_dial_buffer, sizeof(dest));
			ch->dpi_dial_buffer[0] = '\0';
			ch->dpi_dial_pending   = SWITCH_FALSE;

			if (!ivcore_start_call(ch, dest) && ch->dpi_send_cb) {
				ch->dpi_state = (uint8_t)IVP_SIP_STATE_ON_HOOK_ALLOCATED;
				ivp_dpi_send_disconnect_reply(ch,
					(uint8_t)IVP_SIP_REASON_LOCAL_END, ch->dpi_send_cb);
			}
		}

		/* While a call is active it owns rx_ring; otherwise discard idle media. */
		if (!ch->call_uuid[0]) {
			uint32_t avail;
			while ((avail = ring_available(&ch->rx_ring)) > 0)
				ring_read(&ch->rx_ring, scratch,
						  avail < sizeof(scratch) ? avail : (uint32_t)sizeof(scratch));
		}
		switch_yield(20000);
	}

	/* The link died (recv loop exited) while the channel is still live:
	 * hang up so the state machine moves on and the link is respawned. */
	if (switch_channel_ready(chan))
		switch_channel_hangup(chan, SWITCH_CAUSE_NETWORK_OUT_OF_ORDER);
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_on_soft_execute(switch_core_session_t *session)
{
	(void)session;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_kill_channel(switch_core_session_t *session,
											 int sig)
{
	ivcore_channel_t *ch = (ivcore_channel_t *)
		switch_core_session_get_private(session);

	if (!ch) return SWITCH_STATUS_SUCCESS;

	/* SWITCH_SIG_BREAK is sent on every state transition just to wake
	 * blocking I/O — it must NOT terminate the recv thread, otherwise
	 * the very first CS_INIT -> CS_ROUTING transition would kill the
	 * channel before any ACCEPT can arrive from the IVC card.
	 * Only SWITCH_SIG_KILL means the channel is really going away.
	 * Same convention used by mod_portaudio / mod_rtc / mod_khomp. */
	switch (sig) {
	case SWITCH_SIG_KILL:
		ch->running = SWITCH_FALSE;
		break;
	case SWITCH_SIG_BREAK:
	default:
		break;
	}
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_send_dtmf(switch_core_session_t *session,
										  const switch_dtmf_t *dtmf)
{
	(void)session;
	(void)dtmf;
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t channel_receive_message(switch_core_session_t *session,
												switch_core_session_message_t *msg)
{
	ivcore_channel_t *ch = (ivcore_channel_t *)
		switch_core_session_get_private(session);
	/* A call leg signals through the standing link; it must not change the
	 * link's own call_state (the IVP session stays UP between calls). */
	ivcore_channel_t *lk = (ch && ch->link) ? ch->link : ch;

	switch (msg->message_id) {
	case SWITCH_MESSAGE_INDICATE_ANSWER:
		if (ch) {
			if (!ch->link) ch->call_state = IVC_STATE_UP;
			/* The bridged SIP call was answered — tell the matrix the
			 * outbound call connected.  Without this 0xF1 ConnectReply
			 * CPUApp keeps the port in ConnectingOut state indefinitely. */
			if (lk->dpi_send_cb) {
				lk->dpi_state = (uint8_t)IVP_SIP_STATE_CONNECTED_OUT;
				ivp_dpi_send_connect_reply(lk,
					/*success*/ 1,
					/*reason */ (uint8_t)IVP_SIP_REASON_NOT_SET,
					/*state  */ lk->dpi_state,
					lk->dpi_send_cb);
			}
		}
		break;
	case SWITCH_MESSAGE_INDICATE_RINGING:
		if (ch && !ch->link) ch->call_state = IVC_STATE_RINGING;
		break;
	default:
		break;
	}
	return SWITCH_STATUS_SUCCESS;
}

/* =====================================================================
 * State handlers and I/O routine tables
 * ===================================================================*/

static switch_state_handler_table_t channel_event_handlers = {
	/*.on_init*/            channel_on_init,
	/*.on_routing*/         NULL,  /* standard routing runs the dialplan on transfer */
	/*.on_execute*/         NULL,
	/*.on_hangup*/          channel_on_hangup,
	/*.on_exchange_media*/  channel_on_exchange_media,
	/*.on_soft_execute*/    channel_on_soft_execute,
	/*.on_consume_media*/   NULL,
	/*.on_hibernate*/       NULL,
	/*.on_reset*/           NULL,
	/*.on_park*/            NULL,
	/*.on_reporting*/       NULL,
	/*.on_destroy*/         NULL,
};

static switch_io_routines_t channel_io_routines = {
	/*.outgoing_channel*/  channel_outgoing_channel,
	/*.read_frame*/        channel_read_frame,
	/*.write_frame*/       channel_write_frame,
	/*.kill_channel*/      channel_kill_channel,
	/*.send_dtmf*/         channel_send_dtmf,
	/*.receive_message*/   channel_receive_message,
	/*.receive_event*/     NULL,
	/*.state_change*/      NULL,
	/*.read_video_frame*/  NULL,
	/*.write_video_frame*/ NULL,
};

/* =====================================================================
 * Config loader
 * ===================================================================*/

static switch_status_t load_config(void)
{
	switch_xml_t cfg, xml, cards_node, card_node, port_node, param;
	switch_xml_t settings_node;

	ivcore_globals.card_count = 0;
	ivcore_globals.autoconnect_retry_ms = IVP_AUTOCONNECT_RETRY_DEFAULT_MS;

	if (!(xml = switch_xml_open_cfg("ivcore.conf", &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
			"mod_ivcore: ivcore.conf.xml not found - no cards loaded\n");
		return SWITCH_STATUS_SUCCESS;
	}

	/* Optional <settings> section for module-level params. */
	if ((settings_node = switch_xml_child(cfg, "settings"))) {
		for (param = switch_xml_child(settings_node, "param"); param; param = param->next) {
			const char *n = switch_xml_attr_soft(param, "name");
			const char *v = switch_xml_attr_soft(param, "value");
			if (!n || !v) continue;
			if (!strcasecmp(n, "debug"))
				ivcore_globals.debug = switch_true(v) ? SWITCH_TRUE : SWITCH_FALSE;
			else if (!strcasecmp(n, "autoconnect-retry-ms")) {
				int ms = atoi(v);
				if (ms >= 0) {
					ivcore_globals.autoconnect_retry_ms = (uint32_t)ms;
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						"mod_ivcore: invalid autoconnect-retry-ms '%s' - using %u\n",
						v, ivcore_globals.autoconnect_retry_ms);
				}
			}
		}
	}

	if (!(cards_node = switch_xml_child(cfg, "cards"))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
			"mod_ivcore: no <cards> section in ivcore.conf.xml\n");
		switch_xml_free(xml);
		return SWITCH_STATUS_SUCCESS;
	}

	for (card_node = switch_xml_child(cards_node, "card");
		 card_node;
		 card_node = card_node->next)
	{
		const char *cname;
		ivcore_card_t *c;

		if (ivcore_globals.card_count >= MAX_IVC_PROFILES) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"mod_ivcore: MAX_IVC_PROFILES (%d) reached, skipping remaining cards\n",
				MAX_IVC_PROFILES);
			break;
		}

		cname = switch_xml_attr_soft(card_node, "name");
		if (!cname || !*cname) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"mod_ivcore: <card> missing name attribute, skipping\n");
			continue;
		}

		c = &ivcore_globals.cards[ivcore_globals.card_count];
		memset(c, 0, sizeof(*c));

		switch_copy_string(c->name, cname, sizeof(c->name));

		c->tcp_port = IVC_TCP_PORT;
		c->udp_port = IVC_UDP_PORT;
		c->codec    = 'u';
		c->ptime_ms = 20;
		switch_copy_string(c->timer_name, "soft",     sizeof(c->timer_name));
		switch_copy_string(c->context,   "default",   sizeof(c->context));
		switch_copy_string(c->server_ip, "127.0.0.1", sizeof(c->server_ip));

		for (param = switch_xml_child(card_node, "param"); param; param = param->next) {
			const char *n = switch_xml_attr_soft(param, "name");
			const char *v = switch_xml_attr_soft(param, "value");
			if (!n || !v) continue;

			if      (!strcasecmp(n, "login-ip"))       switch_copy_string(c->server_ip,      v, sizeof(c->server_ip));
			else if (!strcasecmp(n, "tcp-port"))       c->tcp_port = atoi(v);
			else if (!strcasecmp(n, "udp-port"))       c->udp_port = atoi(v);
			else if (!strcasecmp(n, "context"))        switch_copy_string(c->context,        v, sizeof(c->context));
			else if (!strcasecmp(n, "codec"))          c->codec    = v[0];
			else if (!strcasecmp(n, "ptime"))          c->ptime_ms = atoi(v);
			else if (!strcasecmp(n, "timer-name"))     switch_copy_string(c->timer_name,     v, sizeof(c->timer_name));
			else if (!strcasecmp(n, "encryption-key")) switch_copy_string(c->encryption_key, v, sizeof(c->encryption_key));
			else if (!strcasecmp(n, "auth-key"))       switch_copy_string(c->auth_key,       v, sizeof(c->auth_key));
			else if (!strcasecmp(n, "autoconnect"))    c->autoconnect = switch_true(v) ? SWITCH_TRUE : SWITCH_FALSE;
		}

		for (port_node = switch_xml_child(card_node, "port");
			 port_node;
			 port_node = port_node->next)
		{
			const char *pname;
			const char *u, *w, *t;
			ivcore_port_t *p;

			if (c->port_count >= MAX_PORTS_PER_CARD) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"mod_ivcore: card '%s' MAX_PORTS_PER_CARD (%d) reached\n",
					c->name, MAX_PORTS_PER_CARD);
				break;
			}

			pname = switch_xml_attr_soft(port_node, "name");
			if (!pname || !*pname) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"mod_ivcore: <port> in card '%s' missing name, skipping\n", c->name);
				continue;
			}

			p = &c->ports[c->port_count];
			memset(p, 0, sizeof(*p));
			switch_copy_string(p->name, pname, sizeof(p->name));

			u = switch_xml_attr_soft(port_node, "username");
			w = switch_xml_attr_soft(port_node, "password");
			t = switch_xml_attr_soft(port_node, "type");
			if (u) switch_copy_string(p->username,    u,                sizeof(p->username));
			if (w) switch_copy_string(p->password,    w,                sizeof(p->password));
			switch_copy_string(p->device_type, (t && *t) ? t : "lqsip", sizeof(p->device_type));
			{
				const char *mode = switch_xml_attr_soft(port_node, "connection-mode");
				p->node_mode = (mode && !strcasecmp(mode, "node")) ? SWITCH_TRUE : SWITCH_FALSE;
			}

			{
				const char *ac  = switch_xml_attr_soft(port_node, "autoconnect");
				const char *acn = switch_xml_attr_soft(port_node, "autoconnect-number");
				/* Inherit card default; port attribute overrides if present. */
				if (ac && *ac)
					p->autoconnect = switch_true(ac) ? SWITCH_TRUE : SWITCH_FALSE;
				else
					p->autoconnect = c->autoconnect;
				switch_copy_string(p->autoconnect_number,
					(acn && *acn) ? acn : "1",
					sizeof(p->autoconnect_number));
			}

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
				"mod_ivcore:   port '%s' username='%s' connection-mode='%s'\n",
				p->name, p->username, p->node_mode ? "node" : "client");

			c->port_count++;
		}

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
			"mod_ivcore: loaded card '%s' - %s:%d codec=%c ptime=%d context=%s ports=%d\n",
			c->name, c->server_ip, c->tcp_port, c->codec, c->ptime_ms,
			c->context, c->port_count);

		ivcore_globals.card_count++;
	}

	switch_xml_free(xml);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
		"mod_ivcore: %d card(s) loaded\n", ivcore_globals.card_count);

	return SWITCH_STATUS_SUCCESS;
}

/* =====================================================================
 * API command helpers
 * ===================================================================*/

static const char *call_state_str(ivcore_call_state_t s)
{
    switch (s) {
    case IVC_STATE_IDLE:       return "idle";
    case IVC_STATE_CONNECTING: return "connecting";
    case IVC_STATE_RINGING:    return "ringing";
    case IVC_STATE_UP:         return "up";
    case IVC_STATE_HANGUP:     return "hangup";
    default:                   return "unknown";
    }
}

static const char *codec_str(ivp_audio_codec_t c)
{
    switch (c) {
    case IVP_CODEC_G711U: return "PCMU";
    case IVP_CODEC_G711A: return "PCMA";
    case IVP_CODEC_G722:  return "G722";
    case IVP_CODEC_PCM:   return "L16";
    default:              return "unknown";
    }
}

/* ivc list  — plain-text table */
static void cmd_list(switch_stream_handle_t *stream)
{
    int i;
    int found = 0;

    stream->write_function(stream,
        "%-4s %-38s %-16s %-12s %-6s %-10s %-8s %-16s\n",
        "#", "UUID", "Dest", "Server", "State", "Codec", "Ptime", "IVP-User");
    stream->write_function(stream,
        "---- "
        "-------------------------------------- "
        "---------------- "
        "------------ "
        "------ "
        "---------- "
        "-------- "
        "----------------\n");

    switch_mutex_lock(ivcore_globals.mutex);
    for (i = 0; i < MAX_IVC_CHANNELS; i++) {
        ivcore_channel_t *ch = ivcore_globals.channels[i];
        const char *uuid;
        if (!ch) continue;
        found++;
        uuid = ch->session ? switch_core_session_get_uuid(ch->session) : "N/A";
        stream->write_function(stream,
            "%-4d %-38s %-16s %-12s %-6s %-10s %-8u %-16s\n",
            i,
            uuid,
            ch->params.called_number[0] ? ch->params.called_number : "-",
            ch->params.server_ip,
            call_state_str(ch->call_state),
            codec_str(ch->active_codec),
            ch->ptime_ms,
            ch->params.username[0] ? ch->params.username : "-");
    }
    switch_mutex_unlock(ivcore_globals.mutex);

    stream->write_function(stream, "\n%d active channel%s\n\n", found, found == 1 ? "" : "s");

    stream->write_function(stream, "Cards loaded: %d\n", ivcore_globals.card_count);
    for (i = 0; i < ivcore_globals.card_count; i++) {
        const ivcore_card_t *c = &ivcore_globals.cards[i];
        stream->write_function(stream,
            "  [%d] %-20s  %s:%d  codec=%c  ptime=%d  context=%s  ports=%d\n",
            i, c->name, c->server_ip, c->tcp_port,
            c->codec, c->ptime_ms, c->context, c->port_count);
    }
}

/* ivc list xml  — XML fragment */
static void cmd_list_xml(switch_stream_handle_t *stream)
{
    int i;

    stream->write_function(stream, "<ivcore>\n");

    stream->write_function(stream, "  <channels count=\"%d\">\n", ivcore_globals.channel_count);
    switch_mutex_lock(ivcore_globals.mutex);
    for (i = 0; i < MAX_IVC_CHANNELS; i++) {
        ivcore_channel_t *ch = ivcore_globals.channels[i];
        const char *uuid;
        if (!ch) continue;
        uuid = ch->session ? switch_core_session_get_uuid(ch->session) : "";
        stream->write_function(stream,
            "    <channel index=\"%d\" uuid=\"%s\" dest=\"%s\" server=\"%s\""
            " state=\"%s\" codec=\"%s\" ptime=\"%u\" ivp-user=\"%s\"/>\n",
            i, uuid,
            ch->params.called_number,
            ch->params.server_ip,
            call_state_str(ch->call_state),
            codec_str(ch->active_codec),
            ch->ptime_ms,
            ch->params.username);
    }
    switch_mutex_unlock(ivcore_globals.mutex);
    stream->write_function(stream, "  </channels>\n");

    stream->write_function(stream, "  <cards count=\"%d\">\n", ivcore_globals.card_count);
    for (i = 0; i < ivcore_globals.card_count; i++) {
        const ivcore_card_t *c = &ivcore_globals.cards[i];
        int j;
        stream->write_function(stream,
            "    <card index=\"%d\" name=\"%s\" server=\"%s\" tcp-port=\"%d\""
            " udp-port=\"%d\" codec=\"%c\" ptime=\"%d\" context=\"%s\" ports=\"%d\">\n",
            i, c->name, c->server_ip, c->tcp_port,
            c->udp_port, c->codec, c->ptime_ms, c->context, c->port_count);
        for (j = 0; j < c->port_count; j++) {
            stream->write_function(stream,
                "      <port index=\"%d\" name=\"%s\" username=\"%s\" type=\"%s\"/>\n",
                j, c->ports[j].name, c->ports[j].username, c->ports[j].device_type);
        }
        stream->write_function(stream, "    </card>\n");
    }
    stream->write_function(stream, "  </cards>\n");

    stream->write_function(stream, "</ivcore>\n");
}

/* =====================================================================
 * SWITCH_STANDARD_API: ivc
 *
 *   ivc list           -- plain-text channel + card table
 *   ivc list xml       -- XML fragment
 *   ivc rescan         -- reload ivcore.conf.xml (only when no calls active)
 *   ivc help           -- usage
 * ===================================================================*/

static const char *ivc_api_usage =
    "USAGE:\n"
    "-----------------------------------------------------------------------\n"
    "ivc list             List active channels and loaded cards (text)\n"
    "ivc list xml         Same as above, as an XML fragment\n"
    "ivc rescan           Reload ivcore.conf.xml (requires no active calls)\n"
    "ivc debug on|off     Enable/disable per-frame HDLC/DPI/transport traces\n"
    "ivc help             Show this message\n"
    "-----------------------------------------------------------------------\n";

SWITCH_STANDARD_API(ivc_cmd)
{
    char *mycmd = NULL;
    char *argv[8] = {0};
    int argc = 0;

    if (zstr(cmd)) {
        stream->write_function(stream, "%s", ivc_api_usage);
        return SWITCH_STATUS_SUCCESS;
    }

    mycmd = strdup(cmd);
    argc = switch_separate_string(mycmd, ' ', argv, (sizeof(argv) / sizeof(argv[0])));

    if (!argc || !argv[0]) {
        stream->write_function(stream, "%s", ivc_api_usage);
        goto done;
    }

    if (!strcasecmp(argv[0], "help")) {
        stream->write_function(stream, "%s", ivc_api_usage);

    } else if (!strcasecmp(argv[0], "list")) {
        if (argv[1] && !strcasecmp(argv[1], "xml")) {
            cmd_list_xml(stream);
        } else {
            cmd_list(stream);
        }

    } else if (!strcasecmp(argv[0], "rescan")) {
        if (ivcore_globals.channel_count > 0) {
            stream->write_function(stream,
                "-ERR Cannot rescan while %d channel%s active\n",
                ivcore_globals.channel_count,
                ivcore_globals.channel_count == 1 ? " is" : "s are");
        } else {
            switch_mutex_lock(ivcore_globals.mutex);
            memset(ivcore_globals.cards, 0, sizeof(ivcore_globals.cards));
            ivcore_globals.card_count = 0;
            switch_mutex_unlock(ivcore_globals.mutex);
            load_config();
            stream->write_function(stream, "+OK %d card%s loaded\n",
                ivcore_globals.card_count,
                ivcore_globals.card_count == 1 ? "" : "s");
        }

    } else if (!strcasecmp(argv[0], "debug")) {
        if (!argv[1]) {
            stream->write_function(stream, "ivc debug is currently %s\nUsage: ivc debug on|off\n",
                ivcore_globals.debug == SWITCH_TRUE ? "ON" : "OFF");
        } else if (!strcasecmp(argv[1], "on")) {
            ivcore_globals.debug = SWITCH_TRUE;
            stream->write_function(stream, "+OK IVC debug logging enabled\n");
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
                "mod_ivcore: per-frame debug logging ENABLED\n");
        } else if (!strcasecmp(argv[1], "off")) {
            ivcore_globals.debug = SWITCH_FALSE;
            stream->write_function(stream, "+OK IVC debug logging disabled\n");
            switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
                "mod_ivcore: per-frame debug logging DISABLED\n");
        } else {
            stream->write_function(stream, "-ERR Usage: ivc debug on|off\n");
        }

    } else {
        stream->write_function(stream, "-ERR Unknown command [%s]\n\n%s", argv[0], ivc_api_usage);
    }

done:
    switch_safe_free(mycmd);
    return SWITCH_STATUS_SUCCESS;
}

/* =====================================================================
 * Autoconnect session spawner (shared by module load and post-call respawn)
 * ===================================================================*/

#define IVP_AUTOCONNECT_RESPAWN_MS 500

typedef struct {
    int ci;
    int pi;
    uint32_t delay_ms;
} autoconnect_retry_args_t;

static void *autoconnect_retry_thread(switch_thread_t *thread, void *obj)
{
    autoconnect_retry_args_t *args = (autoconnect_retry_args_t *)obj;
    int ci = args->ci;
    int pi = args->pi;
    uint32_t delay_ms = args->delay_ms;
    (void)thread;
    free(args);

    while (ivcore_globals.running == SWITCH_TRUE) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
            "mod_ivcore: autoconnect retry in %u ms (card=%d port=%d)\n",
            delay_ms, ci, pi);
        switch_yield((switch_interval_time_t)delay_ms * 1000);
        if (ivcore_globals.running == SWITCH_FALSE) break;
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
            "mod_ivcore: retrying autoconnect (card=%d port=%d)\n", ci, pi);
        spawn_autoconnect_session(ci, pi);
        break; /* spawn_autoconnect_session will start another retry if it fails */
    }
    return NULL;
}

static void schedule_autoconnect_delayed(int ci, int pi, uint32_t delay_ms)
{
    autoconnect_retry_args_t *args;
    switch_thread_t    *t;
    switch_threadattr_t *tattr;

    if (ivcore_globals.running == SWITCH_FALSE) return;

    args = (autoconnect_retry_args_t *)malloc(sizeof(*args));
    if (!args) return;
    args->ci = ci;
    args->pi = pi;
    args->delay_ms = delay_ms;

    switch_threadattr_create(&tattr, ivcore_globals.pool);
    switch_threadattr_detach_set(tattr, 1);
    switch_thread_create(&t, tattr, autoconnect_retry_thread, args,
                         ivcore_globals.pool);
}

static void schedule_autoconnect_retry(int ci, int pi)
{
    schedule_autoconnect_delayed(ci, pi, ivcore_globals.autoconnect_retry_ms);
}

static void schedule_autoconnect_respawn(int ci, int pi)
{
    schedule_autoconnect_delayed(ci, pi, IVP_AUTOCONNECT_RESPAWN_MS);
}

static void spawn_autoconnect_session(int ci, int pi)
{
    ivcore_card_t  *c = &ivcore_globals.cards[ci];
    ivcore_port_t  *p = &c->ports[pi];
    switch_core_session_t *ac_session;
    ivcore_channel_t *ch;
    int slot;

    if (!(ac_session = switch_core_session_request(
            ivcore_globals.endpoint_interface,
            SWITCH_CALL_DIRECTION_OUTBOUND,
            SOF_NONE, NULL))) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
            "mod_ivcore: autoconnect card='%s' port='%s' - session request failed, will retry\n",
            c->name, p->name);
        schedule_autoconnect_retry(ci, pi);
        return;
    }

    /* The link struct is owned by the port, not the session pool: call legs
     * hold a pointer to it and may briefly outlive a dying link session. */
    ch = p->link_ch;
    if (!ch) {
        ch = (ivcore_channel_t *)calloc(1, sizeof(*ch));
        p->link_ch = ch;
    } else {
        memset(ch, 0, sizeof(*ch));
    }
    if (!ch) {
        switch_core_session_destroy(&ac_session);
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
            "mod_ivcore: autoconnect card='%s' port='%s' - channel alloc failed\n",
            c->name, p->name);
        return;
    }
    ivcore_channel_init(ch, ac_session, c, p);

    switch_core_session_set_private(ac_session, ch);
    switch_copy_string(ch->params.called_number, p->autoconnect_number,
                       sizeof(ch->params.called_number));

    ch->is_autoconnect       = SWITCH_TRUE;
    ch->autoconnect_card_idx = ci;
    ch->autoconnect_port_idx = pi;

    switch_channel_set_name(ch->channel, "ivcore-autoconnect");
    switch_channel_set_flag(ch->channel, CF_AUDIO);

    {
        switch_caller_profile_t *cp =
            switch_caller_profile_new(
                switch_core_session_get_pool(ac_session),
                "ivcore",
                "XML",
                p->username,
                p->username,
                NULL, NULL, NULL, NULL,
                "mod_ivcore",
                c->context[0] ? c->context : "default",
                "ivcore"
            );
        switch_channel_set_caller_profile(ch->channel, cp);
    }

    if (ivcore_setup_codecs(ac_session, ch) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
            "mod_ivcore: autoconnect card='%s' port='%s' - codec init failed\n",
            c->name, p->name);
        ivcore_channel_free(ch);
        switch_core_session_destroy(&ac_session);
        return;
    }

    switch_mutex_lock(ivcore_globals.mutex);
    for (slot = 0; slot < MAX_IVC_CHANNELS; slot++) {
        if (!ivcore_globals.channels[slot]) {
            ivcore_globals.channels[slot] = ch;
            ivcore_globals.channel_count++;
            break;
        }
    }
    switch_mutex_unlock(ivcore_globals.mutex);

    if (ivp_udp_open(ch)  != SWITCH_STATUS_SUCCESS ||
        ivp_tcp_login(ch) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
            "mod_ivcore: autoconnect card='%s' port='%s' - connect failed, will retry\n",
            c->name, p->name);
        ivcore_channel_free(ch);
        switch_core_session_destroy(&ac_session);
        schedule_autoconnect_retry(ci, pi);
        return;
    }

    ch->running = SWITCH_TRUE;
    {
        switch_threadattr_t *tattr;
        switch_threadattr_create(&tattr, switch_core_session_get_pool(ac_session));
        switch_threadattr_detach_set(tattr, 0);
        switch_thread_create(&ch->rx_thread, tattr, ivp_recv_loop, ch,
                             switch_core_session_get_pool(ac_session));
    }

    if (ivp_send_new(ch) != SWITCH_STATUS_SUCCESS) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
            "mod_ivcore: autoconnect card='%s' port='%s' - send NEW failed, will retry\n",
            c->name, p->name);
        ch->running = SWITCH_FALSE;
        ivcore_channel_free(ch);
        switch_core_session_destroy(&ac_session);
        schedule_autoconnect_retry(ci, pi);
        return;
    }

    switch_channel_mark_pre_answered(ch->channel);
    switch_channel_set_state(ch->channel, CS_INIT);
    switch_core_session_thread_launch(ac_session);

    switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
        "mod_ivcore: autoconnect card='%s' port='%s' connected to %s:%d\n",
        c->name, p->name, c->server_ip, c->tcp_port);
}

#define IVP_AUTOCONNECT_STAGGER_US  250000  /* 250 ms between port logins */

/* During startup the core rejects new sessions until all modules are loaded,
 * so autoconnect must wait for switch_core_ready() instead of running from the
 * module load function. */
static void *autoconnect_startup_thread(switch_thread_t *thread, void *obj)
{
    int ci, pi;
    (void)thread;
    (void)obj;

    while (ivcore_globals.running == SWITCH_TRUE && !switch_core_ready()) {
        switch_yield(100000);
    }

    for (ci = 0; ci < ivcore_globals.card_count; ci++) {
        ivcore_card_t *c = &ivcore_globals.cards[ci];
        for (pi = 0; pi < c->port_count; pi++) {
            if (ivcore_globals.running == SWITCH_FALSE) return NULL;
            if (!c->ports[pi].autoconnect) continue;
            spawn_autoconnect_session(ci, pi);
            switch_yield(IVP_AUTOCONNECT_STAGGER_US);
        }
    }

    return NULL;
}

/* =====================================================================
 * Module load / shutdown
 * ===================================================================*/

SWITCH_MODULE_LOAD_FUNCTION(mod_ivcore_load)
{
	switch_endpoint_interface_t *endpoint_interface;

	memset(&ivcore_globals, 0, sizeof(ivcore_globals));
	ivcore_globals.pool = pool;

	switch_mutex_init(&ivcore_globals.mutex, SWITCH_MUTEX_NESTED, pool);
	ivcore_globals.running = SWITCH_TRUE;

	load_config();

	*module_interface = switch_loadable_module_create_module_interface(pool, modname);

	endpoint_interface = (switch_endpoint_interface_t *)
		switch_loadable_module_create_interface(*module_interface,
												SWITCH_ENDPOINT_INTERFACE);
	endpoint_interface->interface_name = "ivcore";
	endpoint_interface->io_routines    = &channel_io_routines;
	endpoint_interface->state_handler  = &channel_event_handlers;

	ivcore_globals.endpoint_interface = endpoint_interface;

	{
		switch_api_interface_t *api_interface;
		SWITCH_ADD_API(api_interface, "ivc",
					   "IVCore control: ivc [list [xml]|rescan|help]",
					   ivc_cmd, "[list [xml]|rescan|help]");
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
		"mod_ivcore loaded - IVC/IVP endpoint ready\n");

	{
		switch_threadattr_t *tattr;
		switch_threadattr_create(&tattr, pool);
		switch_thread_create(&ivcore_globals.autoconnect_startup_thread, tattr,
							 autoconnect_startup_thread, NULL, pool);
	}

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_ivcore_shutdown)
{
	int i;

	ivcore_globals.running = SWITCH_FALSE;

	if (ivcore_globals.autoconnect_startup_thread) {
		switch_status_t st;
		switch_thread_join(&st, ivcore_globals.autoconnect_startup_thread);
		ivcore_globals.autoconnect_startup_thread = NULL;
	}

	switch_mutex_lock(ivcore_globals.mutex);
	for (i = 0; i < MAX_IVC_CHANNELS; i++) {
		if (ivcore_globals.channels[i]) {
			ivcore_globals.channels[i]->running = SWITCH_FALSE;
		}
	}
	switch_mutex_unlock(ivcore_globals.mutex);

	switch_sleep(200000); /* 200 ms — give receive threads time to exit */

	switch_mutex_destroy(ivcore_globals.mutex);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
		"mod_ivcore unloaded\n");

	return SWITCH_STATUS_SUCCESS;
}
