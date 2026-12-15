/* SPDX-FileCopyrightText: Copyright (c) 2026 misc-de */
/* SPDX-License-Identifier: MIT */
/* What the HAL stand-in was asked to do, and what it should answer. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* A write or read result of HAL_STUB_PASS means "behave": take everything,
 * deliver everything. Anything else - including a negative errno - is what the
 * call returns, which is the point of the whole stub. */
#define HAL_STUB_PASS ((ssize_t) INT32_MIN)

struct hal_stub {
	/* what happened */
	unsigned module_opens, module_refs, module_unrefs, locks;
	unsigned output_opens, input_opens, stream_unrefs;
	/* Opens asked for on a PRIMARY mix port - the brief primary open a
	 * non-primary output uses to get itself routed when no primary is up. */
	unsigned primary_route_opens;
	unsigned writes, reads;
	size_t bytes_written, bytes_read;
	unsigned route_calls, mode_calls, parameter_calls;
	unsigned voice_volume_calls, set_volume_calls, reconfigure_calls;
	unsigned input_device_calls;
	float volume_left, volume_right, voice_volume;
	int mode;
	char last_route[64], last_parameters[128], last_audio_source[64];
	/* Every parameter sent since the last reset, joined by ";". The last one
	 * alone cannot answer "did it send bt_wbs before BT_SCO", and that order
	 * is the whole point of the codec handling. */
	char all_parameters[512];
	char last_input_device[64];
	/* The mix port the output stream was opened on, and its flags. The
	 * flags reach the HAL's openOutputStream through mix_port->flags, so
	 * this is what the HAL would have been told - FAST for the low-latency
	 * sink, PRIMARY for the main one. uint32_t because dm_config_port
	 * stores them that way. */
	uint32_t output_flags;
	char last_output_mix_port[64];

	/* what it should answer */
	bool module_works, open_output_works, open_input_works;
	/* Let exactly this many opens fail and then work again. A bool cannot
	 * express "the move failed, the way back must not" - and that is the
	 * case worth testing, because it is the one that would otherwise leave a
	 * phone without sound. */
	unsigned output_opens_failing;
	bool reconfigure_works, set_mode_works, is_primary;
	/* Whether a primary output stream is already open. false models music
	 * suspended during a call: the fast output then has no primary to route
	 * through and must open one briefly itself. */
	bool has_primary;
	/* Upstream's reconfigure closes the HAL input stream and opens a new
	 * one. These make that visible: how long the stream is gone for, how
	 * many reads arrived while it was, and a reconfigure whose reopen fails
	 * and leaves no stream at all. */
	unsigned reconfigure_ms, reads_during_reconfigure;
	bool reconfigure_loses_stream;
	bool set_input_device_works;
	bool no_set_volume, no_voice_volume;
	ssize_t write_result, read_result;   /* or HAL_STUB_PASS */
	/* Reads deliver a running count, one 32-bit word (= one stereo S16
	 * frame) after the other, starting at 1, instead of a constant. Lets a
	 * test see audio that comes out twice or out of order. */
	bool read_counts;
	uint32_t read_counter;     /* the last word delivered */
	int set_route_result, set_parameters_result, set_mode_result;
	int set_voice_volume_result, set_volume_result;
	unsigned latency_ms;
	size_t buffer_size;
	uint32_t rate, channels;
	bool realcall;             /* DM_OPTION_REALCALL on the module */
	void *enabled_module;      /* dm_config_module the HAL hands out */
};

extern struct hal_stub hal_stub;
void hal_stub_reset(void);

/* writes, reads and bytes_written change on the writer or reader thread: the
 * stub counts them with __atomic, and a test reads them with this while the
 * thread runs. */
#define HAL_STUB_GET(field) __atomic_load_n(&hal_stub.field, __ATOMIC_RELAXED)
