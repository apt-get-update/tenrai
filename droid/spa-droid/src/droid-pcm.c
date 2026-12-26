/* SPDX-FileCopyrightText: Copyright (c) 2026 misc-de */
/* SPDX-License-Identifier: MIT */
/* SPA node: playback and capture through the Android audio HAL.
 *
 * The HAL write blocks until the data has been taken. It must therefore not
 * run on the graph's data thread, hence this layout:
 *
 *   process()        -> writes into a ring buffer      (graph thread)
 *   writer_thread()  -> reads from it, calls pa_droid_stream_write (own thread)
 *
 * Capture is the same thing backwards:
 *
 *   reader_thread()  -> pa_droid_stream_read, puts data into the ring buffer
 *   process()        -> takes it out, hands the buffer to the graph
 *
 * Both directions share this code; which one it is depends on the factory
 * used (api.droid.pcm or api.droid.pcm.source).
 */

#define _GNU_SOURCE             /* the recursive mutex */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

#include <spa/support/dbus.h>
#include <spa/support/plugin.h>
#include <spa/support/log.h>
#include <spa/support/loop.h>
#include <spa/support/system.h>
#include <spa/utils/hook.h>
#include <spa/utils/keys.h>
#include <spa/utils/names.h>
#include <spa/utils/result.h>
#include <spa/utils/ringbuffer.h>
#include <spa/utils/string.h>
#include <spa/node/node.h>
#include <spa/node/io.h>
#include <spa/node/utils.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/param.h>
#include <spa/param/latency-utils.h>
#include <spa/pod/builder.h>
#include <spa/pod/filter.h>
#include <spa/pod/parser.h>

#include <hardware/audio.h>
#include <pulse/sample.h>
#include <pulse/channelmap.h>
#include <pulse/proplist.h>
#include "pulsecore/core.h"
#include "pulsecore/refcnt.h"
#include "pulsecore/hashmap.h"
#include "pulsecore/idxset.h"
#include "droid/droid-util.h"
#include "droid/droid-config.h"
#include "droid/conversion.h"
#include "droid-reserve.h"

#define NAME "droid-pcm"

/* The device (droid-device.c) and the node are separate SPA objects that live
 * in the same process. So that a route change on the device reaches the
 * running HAL stream, nodes register themselves here. Deliberately tiny:
 * there is never more than a handful of nodes. */
#define MAX_REG 8
static struct {
	pthread_mutex_t lock;
	struct { const char *mix_port; struct impl *node; } e[MAX_REG];
} registry = { .lock = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP };  /* route_beside() */

struct impl;
static void registry_add(struct impl *this);
static void registry_remove(struct impl *this);

#define MAX_PORTS       1
#define RING_SIZE       (1u << 18)   /* 256 kB, power of two as spa_ringbuffer needs */
#define DEFAULT_RATE    48000
#define DEFAULT_CHANNELS 2
#define DEFAULT_QUANTUM_LIMIT 8192   /* PipeWire's default.clock.quantum-limit */

struct port {
	uint32_t id;
	bool have_format;
	struct spa_audio_info current_format;

	struct spa_io_buffers *io;

	struct spa_port_info info;
	struct spa_param_info params[5];

	struct buffer {
		struct spa_buffer *outbuf;
		bool queued;
	} buffers[32];
	uint32_t n_buffers;
};

struct impl {
	struct spa_handle handle;
	struct spa_node node;

	struct spa_log *log;
	struct spa_hook_list hooks;
	struct spa_callbacks callbacks;

	struct spa_node_info info;
	struct spa_param_info params[2];

	/* Direction: playback has an input port, capture an output port. */
	bool capture;
	enum spa_direction dir;

	struct port port;

	/* HAL */
	dm_config_device *config;
	dm_config_module *module;
	pa_droid_hw_module *hw;
	pa_droid_stream *stream;
	char mix_port_name[64];
	bool low_latency;           /* mix port is FAST (not PRIMARY): a low-latency sink */
	audio_devices_t input_device;
	char input_port_name[64];   /* empty = look the port up by device type */
	char audio_source[32];      /* Android audio source, e.g. "mic" */
	char hw_options[192];       /* options for the HAL module, see impl_init */
	char config_file[192];
	uint32_t pref_rate;         /* preferred values from the node properties */
	uint32_t pref_channels;
	bool mono;                   /* capture: the HAL gives one channel, the port has two */
	char wanted_port[64];       /* route requested by the device */
	char wanted_route[64];      /* ... under the name the device uses for it */
	bool open_is_bt;            /* the open stream was opened on a BT SCO port */
	char bt_wbs[4];             /* "on"/"off" - the codec BlueZ negotiated, "" = unknown */
	char open_bt_wbs[4];        /* ... as it was when the stream was opened */
	char uplink_mute_state[8];  /* "on"/"off"/"failed" - last answer, "" = never asked */
	bool mode_holds_hal;        /* HAL only kept open for call mode */
	bool in_call;               /* mode is AUDIO_MODE_IN_CALL */
	bool call_mode;             /* mode is IN_CALL or IN_COMMUNICATION, both directions */
	int usb_dir;                /* claim on the USB card (see usb_claim): 0 out, 1 in, -1 none */
	bool usb_announced;         /* droid.usb-call has been emitted once */
	struct spa_dbus *dbus;      /* main loop: the reservation of a USB card */
	struct spa_loop_utils *main_utils;
	bool voip;                  /* capture: mode is AUDIO_MODE_IN_COMMUNICATION */
	float voice_volume;         /* the call's level, < 0: none yet; kept for the next call */
	uint64_t hal_latency_ns;    /* remembered at open time, see latency_ns() */
	/* HAL persistently refuses to take data. Set by the writer/reader
	 * thread, read by process() on the data thread and by the Start command
	 * on the main thread - only ever through __atomic, see hal_failed_get(). */
	bool hal_failed;

	/* handover to the writer thread */
	struct spa_ringbuffer ring;
	uint8_t *ring_data;
	pthread_t writer;
	pthread_mutex_t lock;
	pthread_cond_t cond;
	bool running;            /* only touched under lock, or before the thread exists */
	/* Capture: the reader thread had to drop audio because the ring was
	 * full. Set by the producer, cleared by the consumer, which then skips
	 * its own read index forward to the newest audio. __atomic only. */
	bool ring_overflowed;
	bool started;
	bool drain;

	/* clock: a hardware sink drives the graph itself */
	struct spa_loop *data_loop;
	struct spa_system *data_system;
	struct spa_source timer_source;
	bool timer_added;
	bool timer_broken;       /* the timerfd could not be rearmed */
	struct spa_io_clock *clock;
	struct spa_io_position *position;
	uint64_t next_time;
	/* Written by the clock (timer_start, on_timeout), read by the capture
	 * thread, which may run before timer_start: __atomic for both. */
	uint64_t period_ns;
	uint32_t quantum;
	uint32_t quantum_limit;  /* the largest quantum the graph may ever run */
	uint32_t rate;

	/* instrumentation of the data path */
	bool diag;               /* verbose diagnostics (SPA_DROID_DIAG=1) */
	uint64_t bytes_queued;   /* put into the ring by process() */
	uint64_t bytes_written;  /* handed to the HAL by the writer thread */
	uint32_t n_process;
	uint32_t n_write;
	/* These two are counted on the writer/reader thread (n_overrun on the
	 * data thread for playback) and read elsewhere: __atomic only. */
	uint32_t n_write_err;    /* rejected HAL writes or reads */
	uint32_t n_overrun;      /* blocks dropped because the ring was full */
	uint32_t n_underrun;     /* capture: blocks padded with silence */
};

/* Flags and counters that more than one thread touches. Plain fields were a
 * data race - undefined behaviour, and on arm64 a store the other thread is
 * not obliged to ever see. Same builtins as spa_ringbuffer uses. */
static inline bool hal_failed_get(struct impl *this)
{
	return __atomic_load_n(&this->hal_failed, __ATOMIC_ACQUIRE);
}

static inline void hal_failed_set(struct impl *this, bool v)
{
	__atomic_store_n(&this->hal_failed, v, __ATOMIC_RELEASE);
}

/* Returns the count BEFORE the increment, so "== 0" means "first one". */
static inline uint32_t count_up(uint32_t *counter)
{
	return __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
}

static inline uint32_t count_get(uint32_t *counter)
{
	return __atomic_load_n(counter, __ATOMIC_RELAXED);
}

/* Diagnostics: info by default (invisible below PipeWire's log level), raised
 * to warn with SPA_DROID_DIAG=1 so they show without PIPEWIRE_DEBUG. */
#define DIAG(this, fmt, ...)						\
	do {								\
		if ((this)->diag)					\
			spa_log_warn((this)->log, NAME " [diag] " fmt, ##__VA_ARGS__); \
		else							\
			spa_log_info((this)->log, NAME " [diag] " fmt, ##__VA_ARGS__); \
	} while (0)

static int apply_route(struct impl *this, const char *route);
static int apply_mode(struct impl *this, const char *mode);

/* The audio source to give the HAL. During a VoIP call it is "voice
 * communication", whatever the node was configured with: that is the source
 * the HAL ties its echo canceller and noise suppressor to - Android's VoIP
 * apps record from it, and PulseAudio's droid modules override the source the
 * same way in IN_COMMUNICATION. */
static const char *audio_source(struct impl *this)
{
	return this->voip ? "voice communication" : this->audio_source;
}
struct port;
static void emit_port_info(struct impl *this, struct port *port, bool full);
static void latency_changed(struct impl *this);
static int apply_voice_volume(struct impl *this, const char *value);
static int apply_bt_wbs(struct impl *this, const char *value);
static int apply_uplink_mute(struct impl *this, const char *value);
static void clear_uplink_mute(struct impl *this);
static void apply_hal_parameters(struct impl *this, const char *kv);
static void repeat_modem_calls(pa_droid_hw_module *hw);
/* Bluetooth is commented out of this device's audio_policy XML, so the port
 * for it does not exist in the parsed configuration and has to be built.
 * That lookup lives further down, next to the route handling. */
static dm_config_port *port_by_route_name(struct impl *this, const char *route);
static void bt_sco_announce(struct impl *this, const dm_config_port *dev);
static bool port_is_bt_sco(const dm_config_port *dev);
/* A route to a USB port waits for the HAL to know the card: see usb_claim. */
static bool usb_route_ready(const dm_config_port *dev);
static const char *usb_call_state(struct impl *this);
static void emit_node_info(struct impl *this, bool full);

/* ------------------------------------------------------------------ HAL */

/* Upstream's reconfigure closes the HAL input stream and opens it again; if
 * both the reopen and its fallback fail, the stream is simply gone and the
 * next read dereferences NULL. */
static bool input_stream_alive(struct impl *this)
{
	return this->stream && this->stream->input && this->stream->input->stream;
}

/* The HAL may change rate and channel count while opening, and again each time
 * the stream is opened for another audio source. Our port has already
 * negotiated a format, though - a deviation would silently bend pitch and
 * channel mapping. Only one is ours to mend: a microphone with one channel for
 * a port with two, as the Xperia's input for an app's call (voip_tx) has it;
 * reader_thread() doubles it. The rest fails honestly, with the actual values. */
static bool input_format_fits(struct impl *this, const pa_sample_spec *spec)
{
	const pa_sample_spec *got = pa_droid_stream_sample_spec(this->stream);

	this->mono = got->channels == 1 && spec->channels == 2;
	if (got->rate == spec->rate && got->format == spec->format &&
	    (got->channels == spec->channels || this->mono))
		return true;
	spa_log_error(this->log, NAME " HAL delivered a different format than negotiated: "
			"%u Hz/%u channels/format %d instead of %u Hz/%u channels/format %d",
			got->rate, got->channels, got->format,
			spec->rate, spec->channels, spec->format);
	return false;
}

static int hal_open_input(struct impl *this, const pa_sample_spec *spec,
		const pa_channel_map *map)
{
	dm_config_port *mix, *dev;

	/* Same as on the output side: the HAL wants to know about Bluetooth
	 * before the stream exists, not after. */
	if (this->wanted_route[0])
		bt_sco_announce(this, port_by_route_name(this, this->wanted_route));

	/* Unlike the output side, the input takes the mix port by NAME - so the
	 * pointer-identity trap does not apply here. */
	this->stream = pa_droid_open_input_stream(this->hw, spec, map, this->mix_port_name);
	if (!this->stream) {
		spa_log_error(this->log, NAME " input stream \"%s\" failed",
				this->mix_port_name);
		return -EIO;
	}

	/* Merely opening gives the HAL AUDIO_SOURCE_DEFAULT. Android HALs tie
	 * their microphone processing (gain, noise suppression, echo
	 * cancellation) to the audio source, though. reconfigure_input sets it
	 * and reopens the stream on its own. */
	if (this->audio_source[0]) {
		pa_proplist *pl = pa_proplist_new();
		pa_proplist_sets(pl, EXT_PROP_AUDIO_SOURCE, audio_source(this));
		if (!pa_droid_stream_reconfigure_input(this->stream, spec, map, pl))
			spa_log_warn(this->log, NAME " audio source \"%s\" could not be set",
					audio_source(this));
		else
			DIAG(this, "audio source: %s", audio_source(this));
		pa_proplist_free(pl);
		/* A warning is enough while there is still a stream to record
		 * from, on whatever source. Without one, opening has failed. */
		if (!input_stream_alive(this)) {
			spa_log_error(this->log, NAME " input stream \"%s\" did not "
					"come back after setting its audio source",
					this->mix_port_name);
			pa_droid_stream_unref(this->stream);
			this->stream = NULL;
			return -EIO;
		}
	}

	if (!input_format_fits(this, spec)) {
		pa_droid_stream_unref(this->stream);
		this->stream = NULL;
		return -EINVAL;
	}

	mix = dm_config_find_mix_port(this->hw->enabled_module, this->mix_port_name);
	if (this->wanted_route[0])
		dev = port_by_route_name(this, this->wanted_route);
	else if (this->wanted_port[0])
		dev = dm_config_find_port(this->hw->enabled_module, this->wanted_port);
	else if (this->input_port_name[0])
		dev = dm_config_find_port(this->hw->enabled_module, this->input_port_name);
	else
		dev = mix ? dm_config_find_device_port(mix, this->input_device) : NULL;
	/* A USB microphone only after the HAL has been told about the card. */
	if (dev && !usb_route_ready(dev)) {
		DIAG(this, "\"%s\" waits for the USB card - opening on the default input",
				dev->name);
		if (this->input_port_name[0])
			dev = dm_config_find_port(this->hw->enabled_module, this->input_port_name);
		else
			dev = mix ? dm_config_find_device_port(mix, this->input_device) : NULL;
	}
	if (!dev)
		spa_log_warn(this->log, NAME " input device %#x not found - "
				"HAL keeps its current routing", this->input_device);
	else if (!pa_droid_hw_set_input_device(this->stream, dev))
		spa_log_warn(this->log, NAME " routing to \"%s\" failed", dev->name);
	else
		DIAG(this, "input device set: %s", dev->name);
	/* Which side of the Bluetooth divide this stream was opened on. A later
	 * route change that crosses it needs the stream reopened - see
	 * apply_route(). */
	this->open_is_bt = port_is_bt_sco(dev);
	memcpy(this->open_bt_wbs, this->bt_wbs, sizeof(this->open_bt_wbs));

	/* For input streams pa_droid_stream_get_latency() returns 0 - upstream
	 * never computes it. So estimate it ourselves: one HAL period. */
	{
		size_t bufsz = pa_droid_stream_buffer_size(this->stream);
		uint64_t bytes_per_sec = (uint64_t) spec->rate * 2 * (this->mono ? 1 : spec->channels);
		this->hal_latency_ns = (bufsz && bytes_per_sec)
			? (uint64_t) bufsz * SPA_NSEC_PER_SEC / bytes_per_sec : 0;
	}
	latency_changed(this);
	spa_log_info(this->log, NAME " capture stream open: %s, %u Hz, %u channels, buffer %zu B",
			this->mix_port_name, spec->rate, this->mono ? 1 : spec->channels,
			pa_droid_stream_buffer_size(this->stream));
	return 0;
}

/* One reference that is never returned; see the note in hal_open(). */
static pa_droid_hw_module *hw_module_keepalive;
/* The HAL's call uplink mute (Set_SpeechCall_UL_Mute) belongs to the module,
 * not to a node - whoever set it, the end of the call takes it back. */
static bool uplink_muted;

/* The HAL has to know about Bluetooth before the stream is opened.
 *
 * pa_droid_stream_set_route() sends BT_SCO=on as a side effect, but it needs
 * an open stream - so on the first open after a route change nothing had told
 * the HAL yet, and it opened a Bluetooth stream that stayed silent: the right
 * PCM device (pcmC0D55p), the chip even fetching the data, and nothing in the
 * ear. Android sets the parameter on the device, before opening. So do we. */
/* Does this port put the audio on the Bluetooth voice link?
 *
 * It decides two things that have to agree: the BT_SCO parameter the HAL is
 * told before opening, and whether a route change needs the stream reopened.
 * One rule, one place - they drifted apart once already. */
static bool port_is_bt_sco(const dm_config_port *dev)
{
	return dev && (dev->type == AUDIO_DEVICE_OUT_BLUETOOTH_SCO ||
	               dev->type == AUDIO_DEVICE_OUT_BLUETOOTH_SCO_HEADSET ||
	               dev->type == AUDIO_DEVICE_OUT_BLUETOOTH_SCO_CARKIT ||
	               dev->type == AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET);
}

static void bt_sco_announce(struct impl *this, const dm_config_port *dev)
{
	bool bt;

	if (!this->hw || !dev)
		return;

	bt = port_is_bt_sco(dev);

	/* And which codec, because the HAL encodes narrow-band CVSD unless told
	 * otherwise while WirePlumber prefers the wide-band profile (mSBC). Get
	 * that wrong and the earbuds decode CVSD bytes as mSBC: the link stands,
	 * BTCVSD Tx Irq is on, the HAL holds pcmC0D55p - and nothing intelligible
	 * arrives. Measured, same tone each time: mSBC air + HAL default, nothing;
	 * CVSD air + HAL default, heard; mSBC air + bt_wbs=on, heard. The
	 * parameter is visible in the mixer, BTCVSD Band goes NB -> WB.
	 *
	 * It goes before BT_SCO=on, so the HAL has the whole picture at once, and
	 * only when somebody told us - guessing here would be a coin toss between
	 * silence and working audio. */
	if (bt && this->bt_wbs[0]) {
		char param[16];
		snprintf(param, sizeof(param), "bt_wbs=%s", this->bt_wbs);
		if (pa_droid_set_parameters(this->hw, param) < 0)
			spa_log_warn(this->log, NAME " the HAL did not take %s", param);
		else
			DIAG(this, "%s sent before opening", param);
	} else if (bt) {
		spa_log_warn(this->log, NAME " no codec known for the Bluetooth link - "
				"the HAL stays on narrow-band CVSD, and a wide-band "
				"headset will hear nothing");
	}

	if (pa_droid_set_parameters(this->hw, bt ? "BT_SCO=on" : "BT_SCO=off") < 0)
		spa_log_warn(this->log, NAME " the HAL did not take BT_SCO=%s",
				bt ? "on" : "off");
	else
		DIAG(this, "BT_SCO=%s sent before opening", bt ? "on" : "off");
}


/* ------------------------------------------------------- USB in a call
 *
 * A call to a USB-C headset or DAC. The MediaTek HAL plays a call there itself
 * (AudioUSBPhoneCallController): it opens the card's PCM on its own, and only
 * once it knows which card that is. Android tells it when the device is
 * plugged in, with the device type and the ALSA numbers:
 *
 *   connect=67108864;card=1;device=0           AUDIO_DEVICE_OUT_USB_HEADSET
 *
 * (hardware/audio.h: "USB devices use the ALSA card and device numbers in the
 * form card=X;device=Y".) Nothing here ever did, so a call routed to
 * output-usb_headset stayed on the earpiece.
 *
 * Two things stand in the way, in this order:
 *
 *   1. WirePlumber has the card (monitor.alsa, USB cards only). Asked through
 *      org.freedesktop.ReserveDevice1.AudioN (droid-reserve.c), alsa.lua
 *      destroys its device and gives the name up; it takes the card back
 *      when we release the name (alsa.lua, "release-requested" and
 *      "available").
 *   2. Its nodes live in this process and close their PCM when the daemon
 *      gets round to destroying them - after the name has moved, not
 *      before. So the PCM itself is the gate (usb_pcm_busy), checked on a
 *      timer until nothing has it open.
 *
 * Then connect, then the route. Until then a route to a USB port is only
 * remembered (usb_route_ready); the call stays where the HAL put it. At the
 * end, in reverse: route away (or mode normal), disconnect, and release once
 * the PCM is closed - WirePlumber probes the card as soon as it has it back,
 * and a PCM the HAL still holds would leave it without a profile.
 *
 * This reacts to the route and the mode it is given - which route a call
 * takes is the policy's business. It only sends anything when a USB sound
 * card really exists (/proc/asound/cardN/usbid): UBports sent the USB connect
 * unconditionally on MediaTek and had calls routed to a USB device nobody had
 * plugged in.
 *
 * The parameter and the card lookup are ported from Jolla's
 * pulseaudio-modules-droid (LGPL-2.1+, Copyright (C) 2026 Jolla Mobile Ltd,
 * Enni Hämäläinen; droid/pulseaudio-modules-droid in this repository):
 * src/droid/module-droid-card.c, port_availability_changed_hook_callback()
 * (connect=%u;card=%d;device=%d), and src/droid/droid-extusbdev.c,
 * inspect_card() (the first PCM device of the card that plays or records).
 * Jolla finds it by opening every PCM (snd_pcm_open), which fails while
 * WirePlumber holds one; /proc/asound/pcm lists them either way and needs no
 * libasound.
 *
 * Everything here runs on the main loop: node set_param, the timer, the
 * D-Bus callbacks. Nothing on the data thread.
 */

#define USB_TICK_MS          100
#define USB_WAIT_TICKS       80     /* 8 s for the card to be given up */
#define USB_WATCH_MS         1000   /* while the HAL has it: still plugged in? */
#define USB_RELEASE_TICKS    30     /* 3 s for the HAL to close it after the call */
#define USB_MAX_PCM          32
#define USB_MAX_SUB          8
/* WirePlumber's ALSA cards reserve at -20 and let go to anything above. */
#define USB_RESERVE_PRIORITY 0

enum usb_state {
	USB_IDLE,        /* no claim */
	USB_RESERVING,   /* asked WirePlumber for the card */
	USB_CLOSING,     /* waiting for the PCM to be closed */
	USB_READY,       /* connect sent, the HAL may route there */
	USB_FAILED,      /* given up, or the card went away; until the claims end */
	USB_RELEASING,   /* no claim left: held until the HAL has closed the PCM */
};

struct usb_card {
	int card, device;
	bool playback, capture;     /* of that PCM device */
	char usbid[16];             /* vendor:product - the same card, not just the same number */
};

/* Where the cards are listed. A test points this at a directory of its own. */
static const char *usb_asound_dir = "/proc/asound";

/* The card belongs to the HAL module, which the nodes share: one state for
 * the process. */
static struct {
	enum usb_state state;
	struct usb_card card;
	unsigned claims[2];         /* [0] playback nodes, [1] capture nodes */
	audio_devices_t type[2];    /* the device type the first claim asked for */
	audio_devices_t sent[2];    /* connected and not disconnected yet; 0 = not */
	unsigned ticks;
	struct spa_log *log;
	struct spa_loop_utils *utils;
	struct spa_source *timer;
	/* Made on the first USB call, kept: connecting blocks the main loop on
	 * the bus (SPA's dbus support has no other way), once is enough. */
	struct spa_dbus_connection *conn;
	struct droid_reserve *reserve;
} usb;

static bool port_is_usb(const dm_config_port *dev)
{
	return dev && (dev->type == AUDIO_DEVICE_OUT_USB_DEVICE ||
	               dev->type == AUDIO_DEVICE_OUT_USB_HEADSET ||
	               dev->type == AUDIO_DEVICE_IN_USB_DEVICE ||
	               dev->type == AUDIO_DEVICE_IN_USB_HEADSET);
}

static SPA_PRINTF_FUNC(3, 4) bool usb_path(char *path, size_t size, const char *fmt, ...)
{
	va_list a;
	int n;

	va_start(a, fmt);
	n = vsnprintf(path, size, fmt, a);
	va_end(a);
	return n > 0 && (size_t) n < size;
}

/* The first line of a small proc file, without its newline; false if none. */
static bool usb_read(char *buf, size_t size, const char *path)
{
	FILE *f = fopen(path, "re");
	bool ok;

	if (!f)
		return false;
	ok = fgets(buf, (int) size, f) != NULL;
	fclose(f);
	if (ok)
		buf[strcspn(buf, "\n")] = '\0';
	return ok;
}

/* snd-usb-audio is the only driver with a usbid file. The PCM device: the
 * first of the card that plays or records, as in Jolla's inspect_card().
 *
 * From /proc/asound/pcm ("01-00: USB Audio : USB Audio : playback 1 :
 * capture 1"), not the cardN/pcmMp directories: those need
 * CONFIG_SND_VERBOSE_PROCFS, which the JP2601's kernel does not have. */
static bool usb_card_inspect(int n, struct usb_card *c)
{
	char path[256], line[256];
	FILE *f;

	memset(c, 0, sizeof(*c));
	c->card = n;
	c->device = -1;
	if (!usb_path(path, sizeof(path), "%s/card%d/usbid", usb_asound_dir, n) ||
	    !usb_read(c->usbid, sizeof(c->usbid), path) ||
	    !usb_path(path, sizeof(path), "%s/pcm", usb_asound_dir) ||
	    !(f = fopen(path, "re")))
		return false;
	while (c->device < 0 && fgets(line, sizeof(line), f)) {
		int card, dev;
		if (sscanf(line, "%d-%d:", &card, &dev) != 2 || card != n ||
		    dev < 0 || dev >= USB_MAX_PCM)
			continue;
		c->playback = strstr(line, " : playback ") != NULL;
		c->capture = strstr(line, " : capture ") != NULL;
		if (c->playback || c->capture)
			c->device = dev;
	}
	fclose(f);
	return c->device >= 0;
}

/* The USB card with the lowest number. */
static int usb_card_find(struct usb_card *found)
{
	struct usb_card c;
	struct dirent *e;
	DIR *d;
	int best = -1;

	if (!(d = opendir(usb_asound_dir)))
		return -errno;
	while ((e = readdir(d))) {
		int n;
		if (strncmp(e->d_name, "card", 4) != 0 || !spa_atoi32(e->d_name + 4, &n, 10) ||
		    n < 0 || (best >= 0 && n >= best))
			continue;
		if (usb_card_inspect(n, &c)) {
			*found = c;
			best = n;
		}
	}
	closedir(d);
	return best >= 0 ? 0 : -ENODEV;
}

/* Still there, and still the same device behind that number? */
static bool usb_card_present(const struct usb_card *c)
{
	char path[256], id[sizeof(c->usbid)];

	return usb_path(path, sizeof(path), "%s/card%d/usbid", usb_asound_dir, c->card) &&
		usb_read(id, sizeof(id), path) && spa_streq(id, c->usbid);
}

/* The device nodes; a test points this elsewhere, and usb_open too. */
static const char *usb_dev_dir = "/dev/snd";
static int (*usb_open)(const char *path, int flags, ...) = open;

/* Does anything still have the card's PCM open?
 *
 * With CONFIG_SND_VERBOSE_PROCFS ALSA says so itself: the substream's
 * status file reads "closed". Without it (the JP2601) the only way to ask is
 * to open the device node, non-blocking, and close it again: EBUSY is the
 * answer. Jolla's inspect_card() opens the PCM the same way. Only done
 * while the HAL has not been told the card, or has been told it is gone. */
static bool usb_pcm_busy(const struct usb_card *c)
{
	static const char dirs[] = { 'p', 'c' };
	char path[256], line[64];
	size_t i;
	int sub, fd;

	for (i = 0; i < SPA_N_ELEMENTS(dirs); i++) {
		bool told = false;

		if (dirs[i] == 'p' ? !c->playback : !c->capture)
			continue;
		for (sub = 0; sub < USB_MAX_SUB; sub++) {
			if (!usb_path(path, sizeof(path), "%s/card%d/pcm%d%c/sub%d/status",
						usb_asound_dir, c->card, c->device, dirs[i], sub) ||
			    !usb_read(line, sizeof(line), path))
				continue;
			told = true;
			if (!spa_strstartswith(line, "closed"))
				return true;
		}
		if (told || !usb_path(path, sizeof(path), "%s/pcmC%dD%d%c", usb_dev_dir,
					c->card, c->device, dirs[i]))
			continue;
		if ((fd = usb_open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC)) >= 0)
			close(fd);
		else if (errno == EBUSY)
			return true;
	}
	return false;
}

/* connect=<audio_devices_t>;card=N;device=M, Jolla's format (%u, connect
 * first). The HAL reads it with AudioParameter, by key. */
static int usb_send(bool connect, audio_devices_t type)
{
	pa_droid_hw_module *hw = hw_module_keepalive;
	char param[96];
	int res;

	snprintf(param, sizeof(param), "%s=%" PRIu32 ";card=%d;device=%d",
			connect ? AUDIO_PARAMETER_DEVICE_CONNECT : AUDIO_PARAMETER_DEVICE_DISCONNECT,
			(uint32_t) type, usb.card.card, usb.card.device);
	if (hw == NULL) {
		spa_log_warn(usb.log, NAME " no HAL module for \"%s\"", param);
		return -EIO;
	}
	if ((res = pa_droid_set_parameters(hw, param)) < 0)
		spa_log_warn(usb.log, NAME " the HAL refused \"%s\" (%d)", param, res);
	else
		spa_log_info(usb.log, NAME " USB card %d: %s", usb.card.card, param);
	return res < 0 ? res : 0;
}

static void usb_connect_dir(int d)
{
	if (usb.claims[d] == 0 || usb.sent[d] != 0)
		return;
	if (usb_send(true, usb.type[d]) == 0)
		usb.sent[d] = usb.type[d];
}

static void usb_disconnect_dir(int d)
{
	if (usb.sent[d] == 0)
		return;
	usb_send(false, usb.sent[d]);
	usb.sent[d] = 0;
}

/* May the HAL be routed to this port now? Anything but USB, always. USB only
 * after the connect: before it the HAL has no card to play the call on. */
static bool usb_route_ready(const dm_config_port *dev)
{
	if (!port_is_usb(dev))
		return true;
	return usb.state == USB_READY &&
		usb.sent[dev->role == DM_CONFIG_ROLE_SINK ? 0 : 1] != 0;
}

static void usb_timer_set(unsigned ms)
{
	struct timespec t = { ms / 1000, (long) (ms % 1000) * SPA_NSEC_PER_MSEC };

	if (usb.timer)
		spa_loop_utils_update_timer(usb.utils, usb.timer, &t, &t, false);
}

/* The reservation and the timer go; the claims and what was sent stay. */
static void usb_let_go(void)
{
	if (usb.timer) {
		spa_loop_utils_destroy_source(usb.utils, usb.timer);
		usb.timer = NULL;
	}
	if (usb.reserve) {
		droid_reserve_destroy(usb.reserve);
		usb.reserve = NULL;
	}
}

/* Back to no call at all. */
static void usb_stop(void)
{
	usb_let_go();
	usb.claims[0] = usb.claims[1] = 0;
	memset(&usb.card, 0, sizeof(usb.card));
	usb.state = USB_IDLE;
	usb.ticks = 0;
}

/* The HAL is told the card is gone before WirePlumber may take it back. */
static void usb_fail(const char *why)
{
	spa_log_error(usb.log, NAME " USB card %d: %s - the call stays off it",
			usb.card.card, why);
	usb_disconnect_dir(0);
	usb_disconnect_dir(1);
	usb.state = USB_FAILED;
	usb_let_go();
}

/* What the call's USB card is doing, as the node property droid.usb-call:
 * "waiting" (reservation, PCM), "connected", "failed" (given up, or
 * unplugged: the policy has to move the call, alsa.lua will not tell it -
 * its device was destroyed for the call), "off" (no claim). Only once the
 * node has had a claim: an emitted key cannot be taken back. */
static const char *usb_call_state(struct impl *this)
{
	if (this->usb_dir < 0)
		return "off";
	switch (usb.state) {
	case USB_READY:  return "connected";
	case USB_FAILED: return "failed";
	default:         return "waiting";
	}
}

static void usb_notify(struct impl *this)
{
	this->usb_announced = true;
	this->info.change_mask |= SPA_NODE_CHANGE_MASK_PROPS;
	emit_node_info(this, false);
}

/* Only from the timer, as usb_reroute. */
static void usb_notify_all(void)
{
	unsigned i;

	pthread_mutex_lock(&registry.lock);
	for (i = 0; i < MAX_REG; i++)
		if (registry.e[i].node && registry.e[i].node->usb_dir >= 0)
			usb_notify(registry.e[i].node);
	pthread_mutex_unlock(&registry.lock);
}

static dm_config_port *wanted_dev(struct impl *this)
{
	return this->wanted_route[0] ? port_by_route_name(this, this->wanted_route) : NULL;
}

/* A route that waited for the connect, applied now. */
static void usb_route_self(struct impl *n)
{
	dm_config_port *dev;

	if (n->usb_dir < 0 || !n->stream)
		return;
	dev = wanted_dev(n);
	if (!port_is_usb(dev) || !usb_route_ready(dev))
		return;
	if (n->capture) {
		if (!input_stream_alive(n) || !pa_droid_hw_set_input_device(n->stream, dev))
			spa_log_warn(n->log, NAME " routing to \"%s\" failed", dev->name);
		else
			DIAG(n, "input device set: %s", dev->name);
	} else if (pa_droid_stream_is_primary(n->stream)) {
		if (pa_droid_stream_set_route(n->stream, dev) < 0)
			spa_log_warn(n->log, NAME " routing to \"%s\" failed", dev->name);
		else
			DIAG(n, "route changed: %s", dev->name);
	}
}

/* Every node whose route waited. Only from the timer: a route change can
 * come in with the registry locked (droid_node_set_route). */
static void usb_reroute(void)
{
	unsigned i;

	pthread_mutex_lock(&registry.lock);
	for (i = 0; i < MAX_REG; i++)
		if (registry.e[i].node)
			usb_route_self(registry.e[i].node);
	pthread_mutex_unlock(&registry.lock);
}

/* The card is free: connect what is claimed. */
static bool usb_advance(void)
{
	if (!usb_card_present(&usb.card)) {
		usb_fail("unplugged before the call got to it");
		return false;
	}
	if (usb_pcm_busy(&usb.card))
		return false;
	usb.state = USB_READY;
	usb_connect_dir(0);
	usb_connect_dir(1);
	usb_timer_set(USB_WATCH_MS);
	return true;
}

static void usb_on_timer(void *data, uint64_t expirations)
{
	enum usb_state before = usb.state;

	switch (usb.state) {
	case USB_RESERVING:
	case USB_CLOSING:
		if (usb.state == USB_CLOSING && usb_advance()) {
			usb_reroute();
			break;
		}
		if (usb.state != USB_FAILED && ++usb.ticks >= USB_WAIT_TICKS)
			usb_fail(usb.state == USB_RESERVING
					? "WirePlumber did not give it up"
					: "its PCM is still open");
		break;
	case USB_READY:
		/* The HAL must not keep a card number that is gone; the policy
		 * learns it from droid.usb-call and moves the route. */
		if (!usb_card_present(&usb.card))
			usb_fail("unplugged");
		break;
	case USB_RELEASING:
		if (usb_card_present(&usb.card) && usb_pcm_busy(&usb.card) &&
		    ++usb.ticks < USB_RELEASE_TICKS)
			break;
		if (usb.ticks >= USB_RELEASE_TICKS)
			spa_log_warn(usb.log, NAME " USB card %d: the HAL keeps its PCM "
					"open after the call - handing it back anyway",
					usb.card.card);
		usb_stop();
		return;   /* no claims, nobody to tell */
	default:
		break;
	}
	/* After this the timer may be gone, the state is what counts. */
	if (usb.state != before)
		usb_notify_all();
}

static void usb_on_acquired(void *data)
{
	if (usb.state == USB_RESERVING)
		usb.state = USB_CLOSING;
}

/* Someone above WirePlumber's priority, or no WirePlumber at all: carry on
 * if the PCM is closed anyway, the status file decides. */
static void usb_on_denied(void *data)
{
	if (usb.state != USB_RESERVING)
		return;
	spa_log_warn(usb.log, NAME " USB card %d: not released over D-Bus - "
			"waiting for its PCM to close", usb.card.card);
	usb.state = USB_CLOSING;
}

static void usb_on_lost(void *data)
{
	spa_log_warn(usb.log, NAME " USB card %d: the reservation was taken away",
			usb.card.card);
}

static const struct droid_reserve_events usb_reserve_events = {
	.acquired = usb_on_acquired,
	.denied = usb_on_denied,
	.lost = usb_on_lost,
};

/* The first claim: the reservation and the timer. */
static void usb_start(struct impl *this)
{
	void *dc = NULL;

	usb.log = this->log;
	usb.utils = this->main_utils;
	usb.ticks = 0;
	if (usb.utils && (usb.timer = spa_loop_utils_add_timer(usb.utils,
					usb_on_timer, NULL)) != NULL)
		usb_timer_set(USB_TICK_MS);

	/* A connection the bus dropped hands out NULL: make a new one. */
	if (this->dbus && usb.conn && !(dc = spa_dbus_connection_get(usb.conn))) {
		spa_dbus_connection_destroy(usb.conn);
		usb.conn = NULL;
	}
	if (this->dbus && !usb.conn && (usb.conn = spa_dbus_get_connection(this->dbus,
					SPA_DBUS_TYPE_SESSION)) != NULL)
		dc = spa_dbus_connection_get(usb.conn);
	if (dc) {
		char name[32];
		snprintf(name, sizeof(name), "Audio%d", usb.card.card);
		usb.reserve = droid_reserve_new(dc, name, "Tenrai call", USB_RESERVE_PRIORITY,
				usb.log, &usb_reserve_events, NULL);
		if (!usb.reserve)
			spa_log_warn(usb.log, NAME " USB card %d: no reservation (%s)",
					usb.card.card, spa_strerror(-errno));
	} else {
		spa_log_warn(usb.log, NAME " USB card %d: no D-Bus - WirePlumber is "
				"not asked for it", usb.card.card);
	}
	usb.state = usb.reserve ? USB_RESERVING : USB_CLOSING;
	spa_log_info(usb.log, NAME " call to USB card %d (%s), PCM device %d",
			usb.card.card, usb.card.usbid, usb.card.device);
}

/* A node's call goes to a USB port. */
static void usb_claim(struct impl *this, const dm_config_port *dev)
{
	int d = this->capture ? 1 : 0;
	bool first = usb.claims[0] + usb.claims[1] == 0;

	/* A new call while the last one's card is still being handed back:
	 * start over, the card may be another one by now. */
	if (first && usb.state == USB_RELEASING)
		usb_stop();
	if (first && usb_card_find(&usb.card) < 0) {
		spa_log_warn(this->log, NAME " the call goes to \"%s\", but there is no "
				"USB sound card in %s - the HAL is not told", dev->name,
				usb_asound_dir);
		return;
	}
	if (d == 0 ? !usb.card.playback : !usb.card.capture) {
		spa_log_warn(this->log, NAME " USB card %d has no %s on PCM device %d - "
				"\"%s\" is not connected", usb.card.card,
				d ? "capture" : "playback", usb.card.device, dev->name);
		if (first)
			memset(&usb.card, 0, sizeof(usb.card));
		return;
	}
	if (first)
		usb_start(this);

	this->usb_dir = d;
	if (usb.claims[d]++ == 0)
		usb.type[d] = dev->type;
	if (usb.state == USB_READY)
		usb_connect_dir(d);
	else if (usb.state == USB_CLOSING && usb.timer == NULL)
		usb_advance();   /* no main loop timer: this one chance */
}

/* The last claim of a direction disconnects it; the last of all lets the
 * card go back to WirePlumber. */
static void usb_unclaim(struct impl *this)
{
	int d = this->usb_dir;

	if (d < 0)
		return;
	this->usb_dir = -1;
	if (usb.claims[d] > 0 && --usb.claims[d] == 0)
		usb_disconnect_dir(d);
	if (usb.claims[0] + usb.claims[1] != 0)
		return;
	if (usb.state == USB_READY && usb.timer && usb_card_present(&usb.card) &&
	    usb_pcm_busy(&usb.card)) {
		usb.state = USB_RELEASING;
		usb.ticks = 0;
		usb_timer_set(USB_TICK_MS);
		return;
	}
	usb_stop();
}

/* claim: before the route reaches the HAL, so the connect comes first.
 * Otherwise: after, so the HAL is off the card before the disconnect. */
static void usb_follow(struct impl *this, const dm_config_port *dev, bool claim)
{
	bool want = this->call_mode && port_is_usb(dev);
	int before = this->usb_dir;

	if (claim && want && this->usb_dir < 0)
		usb_claim(this, dev);
	else if (!claim && !want && this->usb_dir >= 0)
		usb_unclaim(this);
	if (this->usb_dir != before)
		usb_notify(this);
}

/* Everything a fresh stream starts from: what the ring has handed over, what
 * the HAL has taken, and the failure counters that decide when to give up. */
static void reset_counters(struct impl *this)
{
	this->bytes_queued = this->bytes_written = 0;
	this->n_process = this->n_write = 0;
	__atomic_store_n(&this->n_write_err, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&this->n_overrun, 0, __ATOMIC_RELAXED);
	this->n_underrun = 0;
	hal_failed_set(this, false);
}

/* Where the primary node is told to play, open or not. The nodes beside it
 * (fast, voip) get no route of their own. */
static dm_config_port *primary_dev(struct impl *this)
{
	dm_config_port *dev = NULL;
	unsigned i;

	pthread_mutex_lock(&registry.lock);
	for (i = 0; i < MAX_REG; i++)
		if (registry.e[i].node && spa_streq(registry.e[i].mix_port, "primary output") &&
		    registry.e[i].node->wanted_route[0])
			dev = port_by_route_name(this, registry.e[i].node->wanted_route);
	pthread_mutex_unlock(&registry.lock);
	return dev;
}

/* A primary output opened for a moment: it patches every open output to dev. */
static void route_by_primary(struct impl *this, dm_config_port *dev)
{
	dm_config_port *pmix = dm_config_find_mix_port(this->hw->enabled_module, "primary output");
	pa_sample_spec hspec = { .format = PA_SAMPLE_S16LE, .rate = 48000, .channels = 2 };
	pa_channel_map hmap;
	pa_droid_stream *holder;

	pa_channel_map_init_stereo(&hmap);
	holder = pmix ? pa_droid_open_output_stream(this->hw, &hspec, &hmap, pmix, dev) : NULL;
	if (holder) {
		DIAG(this, "no primary open - routed via a brief primary open to %s", dev->name);
		pa_droid_stream_unref(holder);
	} else {
		spa_log_warn(this->log, NAME " no primary stream to route this "
				"output - it may stay silent");
	}
}

/* The primary node is closed (suspended), but an output beside it plays on, as
 * a call app's on the fast one: the new route is for that one too. */
static void route_beside(struct impl *this, const char *route)
{
	unsigned i;

	pthread_mutex_lock(&registry.lock);
	for (i = 0; i < MAX_REG; i++) {
		struct impl *n = registry.e[i].node;
		dm_config_port *dev;

		if (!n || n == this || n->capture || !n->stream || !n->hw ||
		    pa_droid_hw_primary_output_stream(n->hw))
			continue;
		if ((dev = port_by_route_name(n, route)) && usb_route_ready(dev))
			route_by_primary(n, dev);
		break;      /* it patched them all */
	}
	pthread_mutex_unlock(&registry.lock);
}

/* The output half of hal_open(), which the input half has had to itself since
 * hal_open_input(). Same shape: work out the device, tell the HAL what it
 * needs before the stream exists, open, then check what came back. */
static int hal_open_output(struct impl *this)
{
	dm_config_port *mix, *dev;
	pa_sample_spec spec;
	pa_channel_map map;

	/* IMPORTANT: pa_droid_hw_module_get duplicates the configuration
	 * (dm_config_dup). pa_droid_open_output_stream compares ports by POINTER
	 * IDENTITY against hw->enabled_module. Ports from our own copy are
	 * therefore always rejected - they must come from the HAL module. */
	mix = dm_config_find_mix_port(this->hw->enabled_module, this->mix_port_name);
	/* Not dm_config_find_port() alone: the Bluetooth ports are missing from
	 * this device's audio_policy XML, so a name lookup returns nothing and
	 * the fallback below would quietly play to the speaker instead - which is
	 * exactly what it did, while every log line said "BT SCO". */
	dev = this->wanted_route[0] ? port_by_route_name(this, this->wanted_route) : NULL;
	if (!dev && this->wanted_port[0])
		dev = dm_config_find_port(this->hw->enabled_module, this->wanted_port);
	/* Beside the primary output: open where that one plays. The open below
	 * re-routes an open primary to this dev (droid-util.c), and the default
	 * output would take a call from the ear to the loudspeaker. */
	if (!dev && mix && !spa_streq(mix->name, "primary output")) {
		dev = primary_dev(this);
		if (dev && dm_config_find_device_port(mix, dev->type) != dev)
			dev = NULL;
	}
	/* A USB port only after the HAL has been told about the card. */
	if (dev && !usb_route_ready(dev)) {
		DIAG(this, "\"%s\" waits for the USB card - opening on the default output",
				dev->name);
		dev = dm_config_default_output_device(this->hw->enabled_module);
	}
	if (!dev) {
		if (this->wanted_route[0])
			spa_log_warn(this->log, NAME " route \"%s\" is not available - "
					"falling back to the default output",
					this->wanted_route);
		dev = dm_config_default_output_device(this->hw->enabled_module);
	}
	if (!mix || !dev) {
		spa_log_error(this->log, NAME " mix port \"%s\" or default output missing",
				this->mix_port_name);
		pa_droid_hw_module_unref(this->hw);
		this->hw = NULL;
		return -ENOENT;
	}

	spec.format = PA_SAMPLE_S16LE;
	spec.rate = this->port.have_format
		? this->port.current_format.info.raw.rate : this->pref_rate;
	spec.channels = this->port.have_format
		? this->port.current_format.info.raw.channels : this->pref_channels;
	if (spec.channels == 1)
		pa_channel_map_init_mono(&map);
	else
		pa_channel_map_init_stereo(&map);

	bt_sco_announce(this, dev);
	this->open_is_bt = port_is_bt_sco(dev);
	memcpy(this->open_bt_wbs, this->bt_wbs, sizeof(this->open_bt_wbs));

	this->stream = pa_droid_open_output_stream(this->hw, &spec, &map, mix, dev);
	if (!this->stream) {
		spa_log_error(this->log, NAME " output stream \"%s\" -> \"%s\" failed",
				mix->name, dev->name);
		pa_droid_hw_module_unref(this->hw);
		this->hw = NULL;
		return -EIO;
	}

	this->hal_latency_ns = (uint64_t) pa_droid_stream_get_latency(this->stream) * 1000;
	latency_changed(this);
	/* The HAL may override the requested values - for voip_rx it always
	 * does. Miss that and audio plays at the wrong speed. So check and say
	 * so. */
	{
		const pa_sample_spec *got = pa_droid_stream_sample_spec(this->stream);
		if (got && (got->rate != spec.rate || got->channels != spec.channels))
			spa_log_warn(this->log, NAME " HAL took %u Hz/%u channels instead of "
					"%u Hz/%u - audio will sound out of tune",
					got->rate, got->channels, spec.rate, spec.channels);
	}
	spa_log_info(this->log, NAME " stream open: %s -> %s, %u Hz, %u channels, buffer %zu B",
			mix->name, dev->name, spec.rate, spec.channels,
			pa_droid_stream_buffer_size(this->stream));

	/* Without a route the stream opens but stays silent. PulseAudio's
	 * droid-sink does the same (do_routing/update_volumes).
	 * pa_droid_stream_set_route() asserts PRIMARY and aborts on any other
	 * mix port, so only the primary sets the route - and its set_route
	 * patches EVERY open output to the device. A non-primary (fast/voip)
	 * output opened while no primary is open - music suspended during a
	 * call - therefore gets no patch and is silent. Open a primary just
	 * long enough to create the patches, then close it: closing an output
	 * does not release another stream's patch, so this one stays routed.
	 * The primary mix port allows one open, so it must not be held. */
	if (!pa_droid_stream_is_primary(this->stream)) {
		DIAG(this, "not the primary stream - the primary one does the routing");
		if (!pa_droid_hw_primary_output_stream(this->hw))
			route_by_primary(this, dev);
	}
	else if (pa_droid_stream_set_route(this->stream, dev) < 0)
		spa_log_warn(this->log, NAME " routing to \"%s\" failed", dev->name);
	else
		DIAG(this, "routing set: %s", dev->name);

	/* Full scale, and it stays there: the level is applied in the graph.
	 * This HAL accepts set_volume on the primary output and returns success,
	 * but the measured level does not move (RMS 5796 at 100 %, 5734 at 20 %)
	 * - on Android that gain sits in AudioFlinger, above the HAL. */
	pa_droid_hw_module_lock(this->hw);
	if (this->stream->output->stream->set_volume) {
		int r = this->stream->output->stream->set_volume(
				this->stream->output->stream, 1.0f, 1.0f);
		DIAG(this, "HAL volume set to 1.0 (ret %d)", r);
	} else {
		spa_log_warn(this->log, NAME " HAL offers no set_volume - level stays at the HAL default");
	}
	pa_droid_hw_module_unlock(this->hw);

	reset_counters(this);
	return 0;
}

/* Open the HAL: the module first, which both directions share, then whichever
 * half this node is. */
static int hal_open(struct impl *this)
{
	if (this->stream)
		return 0;

	{
		/* Through modargs, so the module's vendor options take effect. This
		 * one is off on this device and concerns the voice path:
		 *
		 *   speaker_before_voice=true routes briefly to the speaker before
		 *                             the mode change; some devices start the
		 *                             call wrong otherwise.
		 *
		 * FuriOS loads module-droid-card without it. Set droid.hw-options in
		 * the node configuration to something else if you disagree.
		 *
		 * Options only take effect on the FIRST open of the module - after
		 * that it lives in the process-wide registry. */
		char args[512];
		pa_modargs *ma;

		snprintf(args, sizeof(args), "config=%s %s",
				this->config_file, this->hw_options);
		ma = pa_modargs_new(args, NULL);
		this->hw = pa_droid_hw_module_get2(pa_compat_core(), ma, "primary");
		pa_modargs_free(ma);
	}
	if (!this->hw) {
		spa_log_error(this->log, NAME " could not open the HAL module");
		return -EIO;
	}
	/* Keep the module loaded for the life of the process.
	 *
	 * Letting the last reference go unloads the Android side through
	 * libhybris, and the next open faults inside the Android linker's own
	 * initialisation:
	 *
	 *   android_linker_init () -> android_dlopen () -> hw_get_module_by_class ()
	 *   -> droid_hw_module_open () -> hal_open ()            SIGSEGV
	 *
	 * That is one open and close per suspend/resume, so it was a matter of
	 * time; it took down the whole daemon when playback fell back from a
	 * Bluetooth headset to the phone. PulseAudio keeps the module for as long
	 * as it runs, and so do we now. The module is not the exclusive part -
	 * the stream is, and that is still opened and closed as before. */
	if (hw_module_keepalive == NULL)
		hw_module_keepalive = pa_droid_hw_module_ref(this->hw);
	DIAG(this, "HAL options: %s", this->hw_options[0] ? this->hw_options : "(none)");

	if (this->capture) {
		pa_sample_spec spec;
		pa_channel_map map;
		int res;

		spec.format = PA_SAMPLE_S16LE;
		spec.rate = this->port.have_format
			? this->port.current_format.info.raw.rate : DEFAULT_RATE;
		spec.channels = this->port.have_format
			? this->port.current_format.info.raw.channels : DEFAULT_CHANNELS;
		if (spec.channels == 1)
			pa_channel_map_init_mono(&map);
		else
			pa_channel_map_init_stereo(&map);

		if ((res = hal_open_input(this, &spec, &map)) < 0) {
			pa_droid_hw_module_unref(this->hw);
			this->hw = NULL;
			return res;
		}
		reset_counters(this);
		return 0;
	}

	return hal_open_output(this);
}

static void hal_close(struct impl *this)
{
	bool had_stream = this->stream != NULL;

	if (this->stream) {
		pa_droid_stream_unref(this->stream);
		this->stream = NULL;
	}
	if (this->hw) {
		pa_droid_hw_module_unref(this->hw);
		this->hw = NULL;
	}
	/* No stream means no delay any more - otherwise the old value would
	 * stand and the graph would account for a latency that no longer
	 * exists. */
	this->hal_latency_ns = 0;
	if (had_stream)
		latency_changed(this);
}

/* How far does audio lag behind the picture?
 *
 * PipeWire cannot guess: it knows neither the HAL's buffers nor our ring
 * buffer in between. Without a report it assumes zero - and then audio runs
 * ahead of video. What we report is the sum of both. */
static uint64_t latency_ns(struct impl *this)
{
	uint32_t stride, idx;
	uint64_t ns;
	int32_t avail;

	/* The HAL's share is queried once at open time and remembered:
	 * pa_droid_stream_get_latency() calls into the HAL, and this function
	 * runs on the graph's data path. A blocking call there would be a
	 * dropout. */
	ns = this->hal_latency_ns;

	stride = 2 * (this->port.have_format
			? this->port.current_format.info.raw.channels : DEFAULT_CHANNELS);
	avail = spa_ringbuffer_get_read_index(&this->ring, &idx);
	if (avail > 0 && this->rate && stride)
		ns += (uint64_t) avail * SPA_NSEC_PER_SEC / ((uint64_t) this->rate * stride);

	return ns;
}

/* The latency changes when the HAL stream opens - then it must be reported
 * again. Flip the SERIAL bit, or nobody notices. */
static void latency_changed(struct impl *this)
{
	uint32_t i;
	for (i = 0; i < SPA_N_ELEMENTS(this->port.params); i++)
		if (this->port.params[i].id == SPA_PARAM_Latency)
			this->port.params[i].flags ^= SPA_PARAM_INFO_SERIAL;
	this->port.info.change_mask |= SPA_PORT_CHANGE_MASK_PARAMS;
	emit_port_info(this, &this->port, false);
}

/* --------------------------------------------------------- clock */

static int set_timeout(struct impl *this, uint64_t time)
{
	struct itimerspec ts;

	ts.it_value.tv_sec  = time / SPA_NSEC_PER_SEC;
	ts.it_value.tv_nsec = time % SPA_NSEC_PER_SEC;
	ts.it_interval.tv_sec = 0;
	ts.it_interval.tv_nsec = 0;
	return spa_system_timerfd_settime(this->data_system, this->timer_source.fd,
			SPA_FD_TIMER_ABSTIME, &ts, NULL);
}

static void timer_stop(struct impl *this)
{
	struct itimerspec ts = { { 0, 0 }, { 0, 0 } };
	if (this->data_system && this->timer_source.fd >= 0)
		spa_system_timerfd_settime(this->data_system, this->timer_source.fd, 0, &ts, NULL);
}

/* One graph cycle per tick - that is what makes process() run at all. */
static void on_timeout(struct spa_source *source)
{
	struct impl *this = source->data;
	uint64_t expirations, nsec;

	if (spa_system_timerfd_read(this->data_system, this->timer_source.fd, &expirations) < 0)
		return;

	nsec = this->next_time;

	/* The quantum size belongs to the graph, not to us. It need not match
	 * the HAL buffer size - the ring buffer decouples the two. Without this
	 * adjustment the clock would keep running at its start value while the
	 * graph already processes a different size. */
	if (this->position && this->position->clock.target_duration &&
	    this->position->clock.target_duration != this->quantum && this->rate) {
		this->quantum = this->position->clock.target_duration;
		__atomic_store_n(&this->period_ns,
				(uint64_t) this->quantum * SPA_NSEC_PER_SEC / this->rate, __ATOMIC_RELAXED);
		DIAG(this, "quantum changed by the graph: %u frames every %llu us",
				this->quantum, (unsigned long long) (this->period_ns / 1000));
	}

	if (this->clock) {
		this->clock->nsec = nsec;
		this->clock->rate = this->clock->target_rate;
		this->clock->position += this->clock->duration;
		this->clock->duration = this->quantum;
		/* In samples, as PipeWire expects it. */
		this->clock->delay = this->rate
			? (int64_t) (latency_ns(this) * this->rate / SPA_NSEC_PER_SEC) : 0;
		this->clock->rate_diff = 1.0;
		this->clock->next_nsec = nsec + this->period_ns;
	}

	spa_node_call_ready(&this->callbacks, SPA_STATUS_HAVE_DATA);

	this->next_time += this->period_ns;
	/* Rearming is what keeps the graph turning. If it ever fails the node
	 * simply stops producing - no error anywhere, a sink that looks healthy
	 * and plays nothing. Say it once, so the journal has the reason. */
	if (set_timeout(this, this->next_time) < 0) {
		if (!this->timer_broken) {
			this->timer_broken = true;
			spa_log_error(this->log, NAME " the clock could not be rearmed - "
					"this node produces nothing until it is restarted");
		}
	}
}

static int timer_start(struct impl *this)
{
	struct timespec now;
	uint32_t rate = this->port.have_format
		? this->port.current_format.info.raw.rate : DEFAULT_RATE;
	uint32_t channels = this->port.have_format
		? this->port.current_format.info.raw.channels : DEFAULT_CHANNELS;
	size_t bufsz = pa_droid_stream_buffer_size(this->stream);
	int res;

	/* Period from the HAL buffer size: buffer_size / (2 bytes * channels) frames */
	this->rate = rate;
	this->quantum = bufsz ? (uint32_t) (bufsz / (2 * (this->mono ? 1 : channels))) : 1024;
	if (this->quantum == 0)
		this->quantum = 1024;
	if (this->position && this->position->clock.target_duration)
		this->quantum = this->position->clock.target_duration;
	__atomic_store_n(&this->period_ns,
			(uint64_t) this->quantum * SPA_NSEC_PER_SEC / rate, __ATOMIC_RELAXED);

	spa_system_clock_gettime(this->data_system, CLOCK_MONOTONIC, &now);
	this->next_time = SPA_TIMESPEC_TO_NSEC(&now) + this->period_ns;
	this->timer_broken = false;
	/* A timer that cannot be armed means no graph cycles at all - the node
	 * would sit there looking healthy and play nothing. */
	if ((res = set_timeout(this, this->next_time)) < 0)
		return res;

	DIAG(this, "clock running: %u frames every %llu us",
			this->quantum, (unsigned long long) (this->period_ns / 1000));
	return 0;
}

/* --------------------------------------------------- writer thread */

static void *writer_thread(void *arg)
{
	struct impl *this = arg;
	size_t chunk = pa_droid_stream_buffer_size(this->stream);
	uint8_t *buf;
	unsigned consecutive_errors = 0;

	if (chunk == 0 || chunk > RING_SIZE / 2)
		chunk = 4096;
	buf = malloc(chunk);
	if (!buf) {
		hal_failed_set(this, true);
		spa_log_error(this->log, NAME " no memory for the writer buffer");
		return NULL;
	}

	while (true) {
		uint32_t idx;
		int32_t avail;
		size_t take;

		pthread_mutex_lock(&this->lock);
		while (this->running &&
		       (avail = spa_ringbuffer_get_read_index(&this->ring, &idx)) < (int32_t) chunk)
			pthread_cond_wait(&this->cond, &this->lock);
		if (!this->running) {
			/* Do not leave the remainder behind when stopping: whatever is
			 * still in the ring gets padded with silence to a full HAL
			 * buffer and written out. Otherwise the last ~21 ms are lost. */
			avail = spa_ringbuffer_get_read_index(&this->ring, &idx);
			if (!this->drain || avail <= 0) {
				pthread_mutex_unlock(&this->lock);
				break;
			}
		}
		pthread_mutex_unlock(&this->lock);

		take = SPA_MIN((size_t) avail, chunk);
		spa_ringbuffer_read_data(&this->ring, this->ring_data, RING_SIZE,
				idx & (RING_SIZE - 1), buf, take);
		spa_ringbuffer_read_update(&this->ring, idx + take);
		if (take < chunk) {
			memset(buf + take, 0, chunk - take);
			DIAG(this, "remainder written out: %zu B data + %zu B silence",
					take, chunk - take);
		}

		{
			ssize_t w = pa_droid_stream_write(this->stream, buf, chunk);
			if (w < 0) {
				/* Do not log per quantum - with a persistent failure that
				 * would be a log storm. First error plus the summary is
				 * enough. */
				if (count_up(&this->n_write_err) == 0)
					spa_log_warn(this->log, NAME " HAL write failed: %zd "
							"(further ones are only counted)", w);
				/* Three failures in a row mean the stream is gone. Writing
				 * on achieves nothing and only burns power. Give up, but
				 * cleanly - the next start reopens everything in hal_open().
				 * The node gets there on its own as soon as WirePlumber
				 * suspends it while idle. */
				if (++consecutive_errors >= 3 && !hal_failed_get(this)) {
					hal_failed_set(this, true);
					spa_log_error(this->log, NAME " HAL takes nothing any more - "
							"playback stopped. The next start will "
							"reopen it.");
				}
			} else {
				consecutive_errors = 0;
				if (this->n_write == 0)
					DIAG(this, "first HAL write ok: %zd of %zu B", w, chunk);
				this->bytes_written += (uint64_t) w;
				this->n_write++;
			}
		}
	}

	free(buf);
	return NULL;
}

/* Capture: put what the HAL delivered into the ring. Returns false if it was
 * dropped because the ring was full. Called only from reader_thread(). */
static bool capture_push(struct impl *this, const uint8_t *buf, size_t size)
{
	uint32_t idx;
	int32_t filled;

	/* The reader thread is the PRODUCER of the ring and only ever moves
	 * the write index. When the ring is full it drops what it just read -
	 * the newest block, whole, so frames stay aligned - and raises
	 * ring_overflowed. The consumer, process_capture(), sees the flag
	 * and skips ITS read index forward to the newest audio, so capture
	 * still does not fall behind.
	 *
	 * It used to make room itself by advancing the read index here.
	 * That is the consumer's index: process() may be in the middle of
	 * copying from exactly that region, and its read_update then moved
	 * the index BACK - the same audio came out twice, and the fill
	 * jumped by whatever the two disagreed on. An even older version of
	 * that code added the fill level on top and pushed the read index
	 * PAST the write index (negative fill, silence, an underrun, the
	 * whole ring thrown away). Neither can happen now: the consumer
	 * skips from its own snapshot of the fill, the write index only
	 * grows behind its back, so the read index never overtakes it. */
	filled = spa_ringbuffer_get_write_index(&this->ring, &idx);
	if (filled < 0 || (size_t) filled + size > RING_SIZE) {
		if (count_up(&this->n_overrun) == 0)
			spa_log_warn(this->log, NAME " ring buffer full, capture drops "
					"audio (further ones are only counted)");
		__atomic_store_n(&this->ring_overflowed, true, __ATOMIC_RELEASE);
		return false;
	}
	spa_ringbuffer_write_data(&this->ring, this->ring_data, RING_SIZE,
			idx & (RING_SIZE - 1), buf, (uint32_t) size);
	spa_ringbuffer_write_update(&this->ring, idx + (uint32_t) size);
	return true;
}

/* One channel becomes two, in place, from the end. The buffer holds twice size. */
static size_t mono_to_stereo(uint8_t *buf, size_t size)
{
	int16_t *p = (int16_t *) buf;
	size_t i;

	for (i = size / 2; i-- > 0; )
		p[2 * i] = p[2 * i + 1] = p[i];
	return size / 2 * 4;
}

/* Capture: pa_droid_stream_read blocks until the next HAL period and thereby
 * sets the pace. Hence a thread of its own as well. */
static void *reader_thread(void *arg)
{
	struct impl *this = arg;
	size_t chunk = pa_droid_stream_buffer_size(this->stream);
	uint8_t *buf;
	unsigned consecutive_errors = 0;

	if (chunk == 0 || chunk > RING_SIZE / 2)
		chunk = 4096;
	buf = malloc(this->mono ? 2 * chunk : chunk);
	if (!buf)
		return NULL;

	while (true) {
		ssize_t r;
		uint64_t wait_ns;
		bool run;

		pthread_mutex_lock(&this->lock);
		run = this->running;
		pthread_mutex_unlock(&this->lock);
		if (!run)
			break;

		r = pa_droid_stream_read(this->stream, buf, chunk);
		if (r <= 0) {
			if (count_up(&this->n_write_err) == 0)
				spa_log_warn(this->log, NAME " HAL read failed: %zd "
						"(further ones are only counted)", r);
			if (++consecutive_errors >= 3 && !hal_failed_get(this)) {
				hal_failed_set(this, true);
				spa_log_error(this->log, NAME " HAL delivers nothing any more - "
						"capture stopped. The next start will "
						"reopen it.");
			}
			/* Do not spin if the HAL fails immediately and permanently.
			 * The clock may not have set the period yet: 10 ms then. */
			wait_ns = __atomic_load_n(&this->period_ns, __ATOMIC_RELAXED);
			usleep((useconds_t) ((wait_ns ? wait_ns : 10 * SPA_NSEC_PER_MSEC) / 1000));
			continue;
		}
		consecutive_errors = 0;

		if (this->n_write == 0)
			DIAG(this, "first HAL read ok: %zd of %zu B", r, chunk);
		this->bytes_written += (uint64_t) r;
		this->n_write++;

		capture_push(this, buf, this->mono ? mono_to_stereo(buf, (size_t) r) : (size_t) r);
	}

	free(buf);
	return NULL;
}

static int writer_start(struct impl *this)
{
	if (this->started)
		return 0;
	/* Empty the ring: an aborted run must not let the next one start with
	 * stale material. The graph is not running yet at this point. */
	spa_ringbuffer_init(&this->ring);
	__atomic_store_n(&this->ring_overflowed, false, __ATOMIC_RELAXED);
	this->running = true;
	this->drain = true;
	/* pthread_create RETURNS the error number and does not touch errno -
	 * reading errno here gave 0 on failure, which reads as success. */
	{
		int err = pthread_create(&this->writer, NULL,
				this->capture ? reader_thread : writer_thread, this);
		if (err != 0) {
			this->running = false;
			return -err;
		}
	}
	this->started = true;
	return 0;
}

/* drain=false discards the remainder immediately (emergency exit),
 * drain=true still writes it out, padded with silence. */
static void writer_stop(struct impl *this, bool drain)
{
	if (!this->started)
		return;
	pthread_mutex_lock(&this->lock);
	this->drain = drain;
	this->running = false;
	pthread_cond_broadcast(&this->cond);
	pthread_mutex_unlock(&this->lock);
	pthread_join(this->writer, NULL);
	this->started = false;
	DIAG(this, "summary: process() %ux / %llu B, HAL %s %ux / %llu B",
			this->n_process, (unsigned long long) this->bytes_queued,
			this->capture ? "Read" : "Write",
			this->n_write, (unsigned long long) this->bytes_written);
	if (this->n_underrun)
		DIAG(this, "%u blocks padded with silence (ring was empty)", this->n_underrun);
	if (count_get(&this->n_write_err) || count_get(&this->n_overrun))
		spa_log_warn(this->log, NAME " trouble during the run: %u rejected HAL %s, "
				"%u dropped blocks (ring full)",
				count_get(&this->n_write_err), this->capture ? "Reads" : "Writes",
				count_get(&this->n_overrun));
}

/* Close the HAL stream and open it again, resuming the graph if it was
 * running.
 *
 * The HAL picks the hardware path when the stream is OPENED, not when a route
 * is set on an open one. Measured both ways: route set while a stream ran ->
 * the HAL kept /dev/snd/pcmC0D0p and the sound came out of the speaker, while
 * every log line said "BT SCO"; route set before opening -> the HAL opened
 * /dev/snd/pcmC0D55p, the Bluetooth PCM device, and the chip fetched the
 * data. So crossing into or out of Bluetooth means closing and opening.
 *
 * `resume` is passed in rather than read from this->started, because after
 * the first attempt the writer is stopped and the flag no longer says what
 * the caller wants - the retry on the old route has to know it too. */
static int hal_restart(struct impl *this, bool resume)
{
	int res;

	timer_stop(this);
	writer_stop(this, true);
	hal_close(this);

	if ((res = hal_open(this)) < 0)
		return res;
	if (!resume)
		return 0;

	if ((res = writer_start(this)) < 0) {
		hal_close(this);
		return res;
	}
	if ((res = timer_start(this)) < 0) {
		writer_stop(this, false);
		hal_close(this);
		return res;
	}
	return 0;
}

/* ------------------------------------------------------------- Node */

static void emit_node_info(struct impl *this, bool full)
{
	uint64_t old = full ? this->info.change_mask : 0;
	/* props MUST be set: libpipewire-module-adapter passes info->props on to
	 * pw_properties_update unchecked - NULL segfaults there. */
	struct spa_dict_item items[7];
	uint32_t n = 0;

	/* "droid-hal" is the identifier PulseAudio's droid module uses.
	 * callaudiod recognises an Android card by nothing else. */
	items[n++] = SPA_DICT_ITEM_INIT("device.api", "droid-hal");
	items[n++] = SPA_DICT_ITEM_INIT("media.class",
			this->capture ? "Audio/Source" : "Audio/Sink");
	items[n++] = SPA_DICT_ITEM_INIT("droid.mix-port", this->mix_port_name);
	if (this->low_latency)
		items[n++] = SPA_DICT_ITEM_INIT("droid.output.low_latency", "true");
	/* Read back by whoever set it: what the HAL took, not what was asked. */
	if (this->uplink_mute_state[0])
		items[n++] = SPA_DICT_ITEM_INIT("droid.uplink-mute",
				this->uplink_mute_state);
	if (this->usb_announced)
		items[n++] = SPA_DICT_ITEM_INIT("droid.usb-call", usb_call_state(this));
	this->info.props = &SPA_DICT_INIT(items, n);

	if (full)
		this->info.change_mask = SPA_NODE_CHANGE_MASK_FLAGS |
					 SPA_NODE_CHANGE_MASK_PROPS |
					 SPA_NODE_CHANGE_MASK_PARAMS;
	if (this->info.change_mask) {
		/* Emitting is synchronous - the stack dict lives long enough. */
		spa_node_emit_info(&this->hooks, &this->info);
		this->info.change_mask = old;
	}
	this->info.props = NULL;
}

static void emit_port_info(struct impl *this, struct port *port, bool full)
{
	uint64_t old = full ? port->info.change_mask : 0;
	struct spa_dict_item items[1];

	/* same trap as on the node: props must not be NULL */
	items[0] = SPA_DICT_ITEM_INIT("port.name", this->capture ? "capture" : "playback");
	port->info.props = &SPA_DICT_INIT(items, 1);

	if (full)
		port->info.change_mask = SPA_PORT_CHANGE_MASK_FLAGS |
					 SPA_PORT_CHANGE_MASK_PROPS |
					 SPA_PORT_CHANGE_MASK_PARAMS;
	if (port->info.change_mask) {
		spa_node_emit_port_info(&this->hooks,
				this->dir, port->id, &port->info);
		port->info.change_mask = old;
	}
	port->info.props = NULL;
}

static int impl_add_listener(void *object, struct spa_hook *listener,
		const struct spa_node_events *events, void *data)
{
	struct impl *this = object;
	struct spa_hook_list save;

	spa_return_val_if_fail(this != NULL, -EINVAL);
	spa_hook_list_isolate(&this->hooks, &save, listener, events, data);

	emit_node_info(this, true);
	emit_port_info(this, &this->port, true);

	spa_hook_list_join(&this->hooks, &save);
	return 0;
}

static int impl_set_callbacks(void *object,
		const struct spa_node_callbacks *callbacks, void *data)
{
	struct impl *this = object;
	spa_return_val_if_fail(this != NULL, -EINVAL);
	this->callbacks = SPA_CALLBACKS_INIT(callbacks, data);
	return 0;
}

static int impl_send_command(void *object, const struct spa_command *command)
{
	struct impl *this = object;
	int res;

	spa_return_val_if_fail(this != NULL, -EINVAL);

	switch (SPA_NODE_COMMAND_ID(command)) {
	case SPA_NODE_COMMAND_Start:
		if (!this->port.have_format) {
			spa_log_error(this->log, NAME " start without a negotiated format");
			return -EIO;
		}
		/* "The next start will reopen it", the writer says when it gives
		 * up - but hal_open() keeps a stream that is still there, and only
		 * a real open clears hal_failed. A Pause and a Start inside the
		 * idle timeout (pausing the music and pressing play again) came
		 * back to the same dead stream, and process() went on dropping
		 * every buffer. During a call the stream is what holds the HAL,
		 * so it is given another try instead of being closed. */
		if (hal_failed_get(this)) {
			if (this->mode_holds_hal)
				hal_failed_set(this, false);
			else
				hal_close(this);
		}
		if ((res = hal_open(this)) < 0)
			return res;
		/* Roll partial state back: otherwise an open HAL stream or a running
		 * thread would be left behind while the node counts as failed. */
		if ((res = writer_start(this)) < 0) {
			spa_log_error(this->log, NAME " could not start the writer thread: %s",
					spa_strerror(res));
			hal_close(this);
			return res;
		}
		if ((res = timer_start(this)) < 0) {
			spa_log_error(this->log, NAME " could not start the clock: %s",
					spa_strerror(res));
			writer_stop(this, false);
			hal_close(this);
			return res;
		}
		DIAG(this, "start command received, writer running");
		break;
	case SPA_NODE_COMMAND_Pause:
		timer_stop(this);
		writer_stop(this, true);
		spa_log_info(this->log, NAME " stopped");
		break;
	case SPA_NODE_COMMAND_Suspend:
		/* Suspend releases the hardware - only then can PulseAudio get the
		 * PCM device back while the sink merely sits idle. During a call it
		 * stays open: there the voice path runs through modem and DSP without
		 * any PipeWire stream playing. */
		timer_stop(this);
		writer_stop(this, true);
		if (this->mode_holds_hal) {
			spa_log_info(this->log, NAME " stopped, HAL stays open for the call");
		} else {
			hal_close(this);
			spa_log_info(this->log, NAME " stopped, HAL released");
		}
		break;
	default:
		return -ENOTSUP;
	}
	return 0;
}

/* Channel positions do NOT belong here: a channel range and fixed positions
 * are mutually exclusive within one format object, and with two fixed variants
 * the adapter promptly negotiated mono. The mapping comes from the node
 * property audio.position (FL,FR) that the device provides. */
static int port_enum_formats(struct impl *this, struct spa_pod_builder *b,
		uint32_t index, struct spa_pod **param)
{
	if (index > 0)
		return 0;

	/* The preferred value goes first in the choice - otherwise the adapter
	 * takes the default and ignores audio.rate from the node properties. That
	 * matters for the VoIP channel: there the HAL insists on 16 kHz. */
	*param = spa_pod_builder_add_object(b,
		SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
		SPA_FORMAT_mediaType,      SPA_POD_Id(SPA_MEDIA_TYPE_audio),
		SPA_FORMAT_mediaSubtype,   SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
		SPA_FORMAT_AUDIO_format,   SPA_POD_Id(SPA_AUDIO_FORMAT_S16_LE),
		SPA_FORMAT_AUDIO_rate,     SPA_POD_CHOICE_RANGE_Int(
						(int) this->pref_rate, 8000, 48000),
		SPA_FORMAT_AUDIO_channels, SPA_POD_CHOICE_RANGE_Int(
						(int) this->pref_channels, 1, 2));
	return 1;
}

static int impl_set_io(void *object, uint32_t id, void *data, size_t size)
{
	struct impl *this = object;

	spa_return_val_if_fail(this != NULL, -EINVAL);

	switch (id) {
	case SPA_IO_Clock:
		this->clock = (size >= sizeof(struct spa_io_clock)) ? data : NULL;
		break;
	case SPA_IO_Position:
		this->position = (size >= sizeof(struct spa_io_position)) ? data : NULL;
		break;
	default:
		return -ENOENT;
	}
	return 0;
}

static int impl_port_enum_params(void *object, int seq,
		enum spa_direction direction, uint32_t port_id,
		uint32_t id, uint32_t start, uint32_t num,
		const struct spa_pod *filter)
{
	struct impl *this = object;
	struct port *port = &this->port;
	struct spa_pod_builder b = { 0 };
	uint8_t buffer[1024];
	struct spa_result_node_params result;
	uint32_t count = 0;
	int res;

	spa_return_val_if_fail(this != NULL, -EINVAL);
	spa_return_val_if_fail(direction == this->dir, -EINVAL);

	result.id = id;
	result.next = start;
next:
	result.index = result.next++;
	spa_pod_builder_init(&b, buffer, sizeof(buffer));

	switch (id) {
	case SPA_PARAM_EnumFormat:
		if ((res = port_enum_formats(this, &b, result.index,
						(struct spa_pod **) &result.param)) <= 0)
			return res;
		break;
	case SPA_PARAM_Format:
		if (!port->have_format)
			return -EIO;
		if (result.index > 0)
			return 0;
		result.param = spa_format_audio_raw_build(&b, id,
				&port->current_format.info.raw);
		break;
	case SPA_PARAM_Buffers:
	{
		/* The buffer must hold the LARGEST quantum the graph may run, not
		 * the one it runs now and not one HAL period. Buffers are sized once,
		 * at negotiation, while the quantum moves at any time - a client that
		 * asks for more latency, or one with less that leaves. Sized for 1024
		 * frames, the sink ran at 2048, and audioconvert (PipeWire 1.6.6)
		 * clamps what it outputs to the buffer but still converts the whole
		 * quantum into it: 8192 B into 4096, the overflow zeroed the next
		 * buffer's header, and the daemon died on it a few cycles later
		 * (core dumps of 5.10.2026, audioconvert.c:4011). PipeWire's own ALSA
		 * nodes size by clock.quantum-limit for the same reason. */
		uint32_t stride = 2 * port->current_format.info.raw.channels;
		size_t size;

		if (!port->have_format)
			return -EIO;
		size = SPA_MAX((size_t) this->quantum_limit * stride,
				this->stream ? pa_droid_stream_buffer_size(this->stream) : 4096);
		if (result.index > 0)
			return 0;
		result.param = spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_ParamBuffers, id,
			SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(2, 2, 16),
			SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
			SPA_PARAM_BUFFERS_size,    SPA_POD_Int((int) size),
			SPA_PARAM_BUFFERS_stride,  SPA_POD_Int((int) stride));
		break;
	}
	case SPA_PARAM_IO:
		if (result.index > 0)
			return 0;
		result.param = spa_pod_builder_add_object(&b,
			SPA_TYPE_OBJECT_ParamIO, id,
			SPA_PARAM_IO_id,   SPA_POD_Id(SPA_IO_Buffers),
			SPA_PARAM_IO_size, SPA_POD_Int(sizeof(struct spa_io_buffers)));
		break;
	case SPA_PARAM_Latency:
	{
		struct spa_latency_info info;
		uint64_t ns;
		if (result.index > 0)
			return 0;
		ns = latency_ns(this);
		/* A sink reports the delay downstream, a source the delay upstream -
		 * hence the direction of our own port. */
		info = SPA_LATENCY_INFO(this->dir,
				.min_ns = (int64_t) ns,
				.max_ns = (int64_t) ns);
		result.param = spa_latency_build(&b, id, &info);
		break;
	}
	default:
		return -ENOENT;
	}

	if (spa_pod_filter(&b, (struct spa_pod **) &result.param, result.param, filter) < 0)
		goto next;

	spa_node_emit_result(&this->hooks, seq, 0, SPA_RESULT_TYPE_NODE_PARAMS, &result);
	if (++count != num)
		goto next;

	return 0;
}

static int port_set_format(struct impl *this, struct port *port,
		uint32_t flags, const struct spa_pod *format)
{
	int res;

	if (format == NULL) {
		/* No format means the port is being torn down. The clock has to go
		 * with it, or it keeps ticking without a data path. */
		timer_stop(this);
		writer_stop(this, true);
		hal_close(this);
		port->have_format = false;
		return 0;
	}

	struct spa_audio_info info = { 0 };
	if ((res = spa_format_parse(format, &info.media_type, &info.media_subtype)) < 0)
		return res;
	if (info.media_type != SPA_MEDIA_TYPE_audio ||
	    info.media_subtype != SPA_MEDIA_SUBTYPE_raw)
		return -EINVAL;
	if (spa_format_audio_raw_parse(format, &info.info.raw) < 0)
		return -EINVAL;
	if (info.info.raw.format != SPA_AUDIO_FORMAT_S16_LE)
		return -EINVAL;

	port->current_format = info;
	port->have_format = true;

	port->info.change_mask |= SPA_PORT_CHANGE_MASK_PARAMS;
	port->params[1] = SPA_PARAM_INFO(SPA_PARAM_Format, SPA_PARAM_INFO_READWRITE);
	emit_port_info(this, port, false);
	return 0;
}

static int impl_port_set_param(void *object,
		enum spa_direction direction, uint32_t port_id,
		uint32_t id, uint32_t flags, const struct spa_pod *param)
{
	struct impl *this = object;

	spa_return_val_if_fail(this != NULL, -EINVAL);
	spa_return_val_if_fail(direction == this->dir, -EINVAL);

	if (id == SPA_PARAM_Format)
		return port_set_format(this, &this->port, flags, param);
	return -ENOENT;
}

static int impl_port_use_buffers(void *object,
		enum spa_direction direction, uint32_t port_id, uint32_t flags,
		struct spa_buffer **buffers, uint32_t n_buffers)
{
	struct impl *this = object;
	struct port *port = &this->port;
	uint32_t i;

	spa_return_val_if_fail(this != NULL, -EINVAL);

	for (i = 0; i < n_buffers && i < SPA_N_ELEMENTS(port->buffers); i++) {
		struct spa_buffer *b = buffers[i];

		/* process() reads and writes datas[0].data directly. A buffer
		 * without a block, or one whose memory the graph did not map, would
		 * be a memcpy against NULL on the data thread - refuse it here,
		 * where the failure is still a negotiation error and not a crash in
		 * the middle of playback. */
		if (b == NULL || b->n_datas < 1 || b->datas[0].data == NULL) {
			spa_log_error(this->log, NAME " buffer %u has no usable memory", i);
			port->n_buffers = 0;
			return -EINVAL;
		}
		port->buffers[i].outbuf = b;
		port->buffers[i].queued = false;
	}
	port->n_buffers = i;
	return 0;
}

static int impl_port_set_io(void *object,
		enum spa_direction direction, uint32_t port_id,
		uint32_t id, void *data, size_t size)
{
	struct impl *this = object;

	spa_return_val_if_fail(this != NULL, -EINVAL);

	if (id != SPA_IO_Buffers)
		return -ENOENT;
	/* Same check impl_set_io already makes for clock and position: the area
	 * belongs to somebody else, and process() writes status and buffer_id
	 * into it on every cycle. Too small an area would be written past its
	 * end. */
	if (data != NULL && size < sizeof(struct spa_io_buffers)) {
		spa_log_error(this->log, NAME " io area is %zu bytes, %zu are needed",
				size, sizeof(struct spa_io_buffers));
		this->port.io = NULL;
		return -EINVAL;
	}
	this->port.io = data;
	return 0;
}

/* Capture: take a free buffer, fill it from the ring, hand it to the graph.
 * If the ring is empty (start-up, dropout) it is padded with silence - a short
 * buffer would be an error as far as the graph is concerned. */
static int process_capture(struct impl *this)
{
	struct port *port = &this->port;
	struct spa_io_buffers *io = port->io;
	struct spa_data *d;
	uint32_t idx, want, take, stride, id;
	int32_t avail;

	if (io == NULL)
		return -EIO;
	if (io->status == SPA_STATUS_HAVE_DATA)
		return SPA_STATUS_HAVE_DATA;

	if (io->buffer_id < port->n_buffers) {
		port->buffers[io->buffer_id].queued = false;
		io->buffer_id = SPA_ID_INVALID;
	}

	for (id = 0; id < port->n_buffers; id++)
		if (!port->buffers[id].queued)
			break;
	if (id == port->n_buffers) {
		io->status = -EPIPE;
		return SPA_STATUS_HAVE_DATA;
	}

	d = &port->buffers[id].outbuf->datas[0];
	stride = 2 * port->current_format.info.raw.channels;
	want = SPA_MIN(d->maxsize, this->quantum * stride);

	avail = spa_ringbuffer_get_read_index(&this->ring, &idx);
	/* The reader thread had to drop audio because the ring was full: skip
	 * the backlog and deliver the newest. Only this function moves the read
	 * index; the skip comes from this snapshot of the fill, which can only
	 * have grown since, so the read index never overtakes the write index.
	 * Whole frames, so the channels do not swap. */
	if (__atomic_exchange_n(&this->ring_overflowed, false, __ATOMIC_ACQ_REL) &&
	    avail > (int32_t) want) {
		uint32_t skip = (uint32_t) avail - want;
		skip -= skip % stride;
		idx += skip;
		avail -= (int32_t) skip;
		spa_ringbuffer_read_update(&this->ring, idx);
	}
	take = SPA_MIN((uint32_t) SPA_MAX(avail, 0), want);
	if (take > 0) {
		spa_ringbuffer_read_data(&this->ring, this->ring_data, RING_SIZE,
				idx & (RING_SIZE - 1), d->data, take);
		spa_ringbuffer_read_update(&this->ring, idx + take);
	}
	if (take < want) {
		memset(SPA_PTROFF(d->data, take, void), 0, want - take);
		this->n_underrun++;
	}

	d->chunk->offset = 0;
	d->chunk->size = want;
	d->chunk->stride = stride;

	if (this->n_process == 0)
		DIAG(this, "first process(): %u B delivered (%u B from the ring)", want, take);
	this->bytes_queued += take;
	this->n_process++;

	port->buffers[id].queued = true;
	io->buffer_id = id;
	io->status = SPA_STATUS_HAVE_DATA;
	return SPA_STATUS_HAVE_DATA;
}

static int impl_process(void *object)
{
	struct impl *this = object;
	struct port *port = &this->port;
	struct spa_io_buffers *io;
	struct spa_buffer *buf;
	struct spa_data *d;
	uint32_t idx, filled, offs, size;

	spa_return_val_if_fail(this != NULL, -EINVAL);

	if (this->capture)
		return process_capture(this);

	if ((io = port->io) == NULL)
		return -EIO;
	if (io->status != SPA_STATUS_HAVE_DATA)
		return SPA_STATUS_OK;
	if (io->buffer_id >= port->n_buffers)
		return -EINVAL;

	buf = port->buffers[io->buffer_id].outbuf;
	d = &buf->datas[0];
	offs = SPA_MIN(d->chunk->offset, d->maxsize);
	size = SPA_MIN(d->chunk->size, d->maxsize - offs);

	/* If the HAL takes nothing any more, stop filling the ring - otherwise it
	 * overflows and we count losses for nothing. */
	if (hal_failed_get(this)) {
		io->status = SPA_STATUS_NEED_DATA;
		return SPA_STATUS_NEED_DATA;
	}

	filled = spa_ringbuffer_get_write_index(&this->ring, &idx);
	if (filled + size > RING_SIZE) {
		if (count_up(&this->n_overrun) == 0)
			spa_log_warn(this->log, NAME " ring buffer full, %u bytes dropped "
					"(further ones are only counted)", size);
	} else {
		spa_ringbuffer_write_data(&this->ring, this->ring_data, RING_SIZE,
				idx & (RING_SIZE - 1),
				SPA_PTROFF(d->data, offs, void), size);
		spa_ringbuffer_write_update(&this->ring, idx + size);
		if (this->n_process == 0)
			DIAG(this, "first process(): %u B queued", size);
		this->bytes_queued += size;
		this->n_process++;

		pthread_mutex_lock(&this->lock);
		pthread_cond_signal(&this->cond);
		pthread_mutex_unlock(&this->lock);
	}

	io->status = SPA_STATUS_NEED_DATA;
	return SPA_STATUS_NEED_DATA;
}

/* The only way a route change from the device reaches this code: device and
 * node run in different processes (device in WirePlumber, node in the PipeWire
 * daemon). WirePlumber passes the route name across as an SPA_PROP_params
 * pair. */
static int impl_node_set_param(void *object, uint32_t id, uint32_t flags,
		const struct spa_pod *param)
{
	struct impl *this = object;
	const struct spa_pod_prop *prop;
	const struct spa_pod_object *obj;

	spa_return_val_if_fail(this != NULL, -EINVAL);

	if (id != SPA_PARAM_Props || param == NULL)
		return -ENOENT;

	obj = (const struct spa_pod_object *) param;
	SPA_POD_OBJECT_FOREACH(obj, prop) {
		struct spa_pod_parser prs;
		struct spa_pod_frame f;

		if (prop->key != SPA_PROP_params)
			continue;

		spa_pod_parser_pod(&prs, &prop->value);
		if (spa_pod_parser_push_struct(&prs, &f) < 0)
			continue;
		while (true) {
			const char *key, *val;
			if (spa_pod_parser_get_string(&prs, &key) < 0)
				break;
			if (spa_pod_parser_get_string(&prs, &val) < 0)
				break;
			if (spa_streq(key, "droid.route"))
				apply_route(this, val);
			else if (spa_streq(key, "droid.mode"))
				apply_mode(this, val);
			else if (spa_streq(key, "droid.voice-volume"))
				apply_voice_volume(this, val);
			else if (spa_streq(key, "droid.bt-wbs"))
				apply_bt_wbs(this, val);
			else if (spa_streq(key, "droid.uplink-mute"))
				apply_uplink_mute(this, val);
			else if (spa_streq(key, "droid.hal-parameters"))
				apply_hal_parameters(this, val);
		}
		spa_pod_parser_pop(&prs, &f);
	}
	return 0;
}

static const struct spa_node_methods impl_node = {
	SPA_VERSION_NODE_METHODS,
	.add_listener = impl_add_listener,
	.set_param = impl_node_set_param,
	.set_callbacks = impl_set_callbacks,
	.set_io = impl_set_io,
	.send_command = impl_send_command,
	.port_enum_params = impl_port_enum_params,
	.port_set_param = impl_port_set_param,
	.port_use_buffers = impl_port_use_buffers,
	.port_set_io = impl_port_set_io,
	.process = impl_process,
};

/* --------------------------------------------------------- Handle */

static int impl_get_interface(struct spa_handle *handle, const char *type, void **interface)
{
	struct impl *this = (struct impl *) handle;

	spa_return_val_if_fail(handle != NULL && interface != NULL, -EINVAL);

	if (spa_streq(type, SPA_TYPE_INTERFACE_Node))
		*interface = &this->node;
	else
		return -ENOENT;
	return 0;
}

static int impl_clear(struct spa_handle *handle)
{
	struct impl *this = (struct impl *) handle;

	registry_remove(this);
	usb_unclaim(this);
	timer_stop(this);
	if (this->timer_added) {
		spa_loop_remove_source(this->data_loop, &this->timer_source);
		this->timer_added = false;
	}
	if (this->timer_source.fd >= 0) {
		spa_system_close(this->data_system, this->timer_source.fd);
		this->timer_source.fd = -1;
	}
	writer_stop(this, false);
	hal_close(this);
	if (this->config) {
		dm_config_free(this->config);
		this->config = NULL;
	}
	free(this->ring_data);
	this->ring_data = NULL;
	pthread_mutex_destroy(&this->lock);
	pthread_cond_destroy(&this->cond);
	return 0;
}

static size_t impl_get_size(const struct spa_handle_factory *factory,
		const struct spa_dict *params)
{
	return sizeof(struct impl);
}

static int impl_init(const struct spa_handle_factory *factory,
		struct spa_handle *handle,
		const struct spa_dict *info,
		const struct spa_support *support,
		uint32_t n_support)
{
	struct impl *this;
	struct port *port;
	const char *str;
	int res;

	spa_return_val_if_fail(factory != NULL && handle != NULL, -EINVAL);

	handle->get_interface = impl_get_interface;
	handle->clear = impl_clear;

	this = (struct impl *) handle;
	/* The factory in use decides which direction this is. */
	this->capture = spa_streq(factory->name, "api.droid.pcm.source");
	this->dir = this->capture ? SPA_DIRECTION_OUTPUT : SPA_DIRECTION_INPUT;
	this->log = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_Log);
	this->data_loop = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_DataLoop);
	this->data_system = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_DataSystem);
	/* Both optional, both the main loop's: a USB card in a call, see usb_claim. */
	this->dbus = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_DBus);
	this->main_utils = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_LoopUtils);
	this->usb_dir = -1;
	if (!this->data_loop || !this->data_system) {
		spa_log_error(this->log, NAME " DataLoop/DataSystem missing from the support array");
		return -EINVAL;
	}

	str = getenv("SPA_DROID_DIAG");
	this->diag = str && spa_atob(str);
	this->voice_volume = -1.0f;

	this->timer_source.func = on_timeout;
	this->timer_source.data = this;
	this->timer_source.fd = spa_system_timerfd_create(this->data_system,
			CLOCK_MONOTONIC, SPA_FD_CLOEXEC | SPA_FD_NONBLOCK);
	if (this->timer_source.fd < 0) {
		spa_log_error(this->log, NAME " no timer - the node would never "
				"run a cycle");
		return this->timer_source.fd;
	}
	this->timer_source.mask = SPA_IO_IN;
	this->timer_source.rmask = 0;
	spa_loop_add_source(this->data_loop, &this->timer_source);
	this->timer_added = true;

	spa_hook_list_init(&this->hooks);
	this->node.iface = SPA_INTERFACE_INIT(
			SPA_TYPE_INTERFACE_Node, SPA_VERSION_NODE, &impl_node, this);

	this->info = SPA_NODE_INFO_INIT();
	if (this->capture)
		this->info.max_output_ports = MAX_PORTS;
	else
		this->info.max_input_ports = MAX_PORTS;
	this->info.flags = SPA_NODE_FLAG_RT;
	this->params[0] = SPA_PARAM_INFO(SPA_PARAM_EnumFormat, SPA_PARAM_INFO_READ);
	this->params[1] = SPA_PARAM_INFO(SPA_PARAM_Props, SPA_PARAM_INFO_WRITE);
	this->info.params = this->params;
	this->info.n_params = 2;

	port = &this->port;
	port->id = 0;
	port->info = SPA_PORT_INFO_INIT();
	port->info.flags = SPA_PORT_FLAG_NO_REF;
	if (this->capture)
		port->info.flags |= SPA_PORT_FLAG_LIVE | SPA_PORT_FLAG_PHYSICAL |
				    SPA_PORT_FLAG_TERMINAL;
	port->params[0] = SPA_PARAM_INFO(SPA_PARAM_EnumFormat, SPA_PARAM_INFO_READ);
	port->params[1] = SPA_PARAM_INFO(SPA_PARAM_Format, SPA_PARAM_INFO_WRITE);
	port->params[2] = SPA_PARAM_INFO(SPA_PARAM_Buffers, SPA_PARAM_INFO_READ);
	port->params[3] = SPA_PARAM_INFO(SPA_PARAM_IO, SPA_PARAM_INFO_READ);
	port->params[4] = SPA_PARAM_INFO(SPA_PARAM_Latency, SPA_PARAM_INFO_READ);
	port->info.params = port->params;
	port->info.n_params = 5;

	/* Which mix port? The primary output or input by default. */
	str = info ? spa_dict_lookup(info, "droid.mix-port") : NULL;
	snprintf(this->mix_port_name, sizeof(this->mix_port_name), "%s",
			str ? str : (this->capture ? "primary input" : "primary output"));

	/* Capture source: the built-in microphone by default, redirectable to a
	 * named device port via droid.device-port (e.g. "Wired Headset Mic"). */
	this->input_device = AUDIO_DEVICE_IN_BUILTIN_MIC;
	str = info ? spa_dict_lookup(info, "droid.device-port") : NULL;
	if (str)
		snprintf(this->input_port_name, sizeof(this->input_port_name), "%s", str);
	/* On a playback node the same property names the output device, e.g.
	 * "Telephony Tx" for the call uplink. The device route policy only
	 * drives the main nodes, so nothing overwrites it. */
	if (str && !this->capture)
		snprintf(this->wanted_port, sizeof(this->wanted_port), "%s", str);

	/* Preferred format from the node properties. The VoIP channel runs at
	 * 16 kHz, the primary one at 48. */
	this->pref_rate = DEFAULT_RATE;
	this->pref_channels = DEFAULT_CHANNELS;
	this->quantum_limit = DEFAULT_QUANTUM_LIMIT;
	if (info) {
		/* Set by PipeWire's adapter from the daemon's settings. */
		if ((str = spa_dict_lookup(info, "clock.quantum-limit")))
			spa_atou32(str, &this->quantum_limit, 10);
		if ((str = spa_dict_lookup(info, "audio.rate")))
			spa_atou32(str, &this->pref_rate, 10);
		if ((str = spa_dict_lookup(info, "audio.channels")))
			spa_atou32(str, &this->pref_channels, 10);
	}
	if (this->pref_rate < 8000 || this->pref_rate > 48000)
		this->pref_rate = DEFAULT_RATE;
	if (this->pref_channels < 1 || this->pref_channels > 2)
		this->pref_channels = DEFAULT_CHANNELS;
	if (this->quantum_limit < 1024 || this->quantum_limit > 65536)
		this->quantum_limit = DEFAULT_QUANTUM_LIMIT;

	/* Vendor options for the HAL module. See hal_open() for the default. */
	str = info ? spa_dict_lookup(info, "droid.hw-options") : NULL;
	snprintf(this->hw_options, sizeof(this->hw_options), "%s",
			str ? str : "speaker_before_voice=true");

	/* Android audio source. "mic" is what the HAL expects for the built-in
	 * microphone; telephony would use "voice_call" or "voice communication".
	 * Empty leaves AUDIO_SOURCE_DEFAULT in place. */
	str = info ? spa_dict_lookup(info, "droid.audio-source") : NULL;
	snprintf(this->audio_source, sizeof(this->audio_source), "%s", str ? str : "mic");

	str = info ? spa_dict_lookup(info, "droid.config") : NULL;
	snprintf(this->config_file, sizeof(this->config_file), "%s",
			str ? str : "/vendor/etc/audio_policy_configuration.xml");
	this->config = pa_parse_droid_audio_config(this->config_file);
	if (!this->config) {
		spa_log_error(this->log, NAME " HAL configuration not readable");
		res = -EIO;
		goto error;
	}
	if (!(this->module = dm_config_find_module(this->config, "primary"))) {
		res = -ENOENT;
		goto error;
	}

	/* A FAST (not PRIMARY) output mix port makes this a low-latency sink;
	 * the flags are authoritative, not the port's name. Capture is never one.
	 * Re-exposed in emit_node_info as droid.output.low_latency. */
	if (!this->capture) {
		dm_config_port *m = dm_config_find_mix_port(this->module, this->mix_port_name);
		this->low_latency = m && (m->flags & AUDIO_OUTPUT_FLAG_FAST) &&
			!(m->flags & AUDIO_OUTPUT_FLAG_PRIMARY);
	}

	/* Load the HAL module now, while the process is still young.
	 *
	 * libhybris brings its own Android linker, and that linker wants a
	 * particular region of the address space. Opened late - after the
	 * Bluetooth codecs have been loaded, say - it does not get it and faults
	 * inside android_linker_init(), taking the whole daemon down. That is how
	 * playback falling back from a headset to the phone killed the sound:
	 * the process had played over Bluetooth all along and reached for the HAL
	 * for the very first time at the worst possible moment.
	 *
	 * So the first node to be created opens the module and never gives it
	 * back (see the keepalive below). The module is not the exclusive part -
	 * the stream is, and that one is still opened only when something plays. */
	if (hw_module_keepalive == NULL) {
		char args[512];
		pa_modargs *ma;

		snprintf(args, sizeof(args), "config=%s %s",
				this->config_file, this->hw_options);
		if ((ma = pa_modargs_new(args, NULL)) != NULL) {
			pa_droid_hw_module *hw;
			hw = pa_droid_hw_module_get2(pa_compat_core(), ma, "primary");
			pa_modargs_free(ma);
			if (hw != NULL)
				hw_module_keepalive = hw;
			else
				spa_log_warn(this->log, NAME
						" HAL module not loadable up front");
		}
	}

	this->ring_data = malloc(RING_SIZE);
	if (!this->ring_data) {
		res = -ENOMEM;
		goto error;
	}
	spa_ringbuffer_init(&this->ring);
	pthread_mutex_init(&this->lock, NULL);
	pthread_cond_init(&this->cond, NULL);

	registry_add(this);
	spa_log_info(this->log, NAME " ready for mix port \"%s\"", this->mix_port_name);
	return 0;

	/* A failed init is NOT followed by impl_clear() - the loader frees the
	 * handle and is done with it. So everything acquired above has to go
	 * here, and the timer above all: it is registered with the data loop,
	 * which would keep polling an fd whose spa_source points into memory
	 * that is about to be freed. Every early return below the timerfd used
	 * to leak exactly that. */
error:
	if (this->timer_added) {
		spa_loop_remove_source(this->data_loop, &this->timer_source);
		this->timer_added = false;
	}
	if (this->timer_source.fd >= 0) {
		spa_system_close(this->data_system, this->timer_source.fd);
		this->timer_source.fd = -1;
	}
	if (this->config) {
		dm_config_free(this->config);
		this->config = NULL;
	}
	free(this->ring_data);
	this->ring_data = NULL;
	return res;
}

/* Finds the device port for a PulseAudio route name ("output-earpiece"). The
 * device reports routes under those names while the HAL only knows its own
 * ("Earpiece") - this is where they are translated. */
static dm_config_port *port_by_route_name(struct impl *this, const char *route)
{
	dm_config_module *module = this->hw ? this->hw->enabled_module : this->module;
	dm_config_port *port;
	void *state;

	if (!module)
		return NULL;

	for (port = dm_list_first_data(module->device_ports, &state); port;
	     port = dm_list_next_data(module->device_ports, &state)) {
		const char *name = NULL;
		bool ok = port->role == DM_CONFIG_ROLE_SINK
			? pa_droid_output_port_name(port->type, &name)
			: pa_droid_input_port_name(port->type, &name);
		if (ok && spa_streq(name, route))
			return port;
	}

	/* Bluetooth is missing from this device's audio_policy XML - the whole
	 * section is commented out, lines 167-217, and takes every BT SCO and
	 * A2DP device port with it. The HAL does not read that file; when
	 * routing it only gets the device type. So we add the port ourselves,
	 * once, into the module's own lists.
	 *
	 * Registering it there rather than keeping it aside matters:
	 * pa_droid_open_output_stream() checks the port it is handed against
	 * dm_config_find_device_port(), which searches exactly those lists. A
	 * port that only we know about is refused, and the stream never opens.
	 *
	 * Ownership follows the config's own rule - module->ports frees the
	 * ports, device_ports is a view - so the allocation has to match. */
	{
		static const struct {
			const char *route;
			const char *name;
			audio_devices_t type;
			dm_config_role_t role;
		} missing[] = {
			{ "output-bluetooth_sco",        "BT SCO",
			  AUDIO_DEVICE_OUT_BLUETOOTH_SCO,        DM_CONFIG_ROLE_SINK },
			{ "input-bluetooth_sco_headset", "BT SCO Headset Mic",
			  AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET, DM_CONFIG_ROLE_SOURCE },
		};
		size_t i;

		for (i = 0; i < SPA_N_ELEMENTS(missing); i++) {
			dm_config_port *p;

			if (!spa_streq(route, missing[i].route))
				continue;

			p = pa_xnew0(dm_config_port, 1);
			p->module = module;
			p->port_type = DM_CONFIG_TYPE_DEVICE_PORT;
			p->name = pa_xstrdup(missing[i].name);
			p->address = pa_xstrdup("");
			p->role = missing[i].role;
			p->type = missing[i].type;
			p->profiles = dm_list_new();

			dm_list_push_back(module->ports, p);
			dm_list_push_back(module->device_ports, p);
			spa_log_info(this->log, NAME " \"%s\" is missing from the audio "
					"policy configuration - added it", p->name);
			return p;
		}
	}

	return NULL;
}

static int apply_route_to_hal(struct impl *this, const char *route);

/* Apply a route. While the HAL is still closed the request is only
 * remembered and applied at the next hal_open(). A call to a USB port claims
 * the card first and releases it after it has moved away, see usb_follow. */
static int apply_route(struct impl *this, const char *route)
{
	int res;

	usb_follow(this, port_by_route_name(this, route), true);
	res = apply_route_to_hal(this, route);
	usb_follow(this, wanted_dev(this), false);
	return res;
}

static int apply_route_to_hal(struct impl *this, const char *route)
{
	dm_config_port *dev;
	int res;

	if (!(dev = port_by_route_name(this, route))) {
		spa_log_warn(this->log, NAME " route \"%s\" is unknown to the HAL", route);
		return -ENOENT;
	}

	/* Crossing into or out of Bluetooth SCO changes which PCM device the HAL
	 * opens, and it only decides that while opening - patching the route on
	 * the open stream leaves the audio where it was, silently. So that one
	 * move goes through a reopen.
	 *
	 * Only that one: speaker, earpiece and the wired accessories all share
	 * the primary PCM device and reroute perfectly well on an open stream -
	 * that is how calls switch to the earpiece today. Tearing the stream
	 * down for them would buy nothing and cost a gap in the audio. */
	if (this->stream && port_is_bt_sco(dev) != this->open_is_bt) {
		char prev_port[sizeof(this->wanted_port)];
		char prev_route[sizeof(this->wanted_route)];
		bool resume = this->started;

		memcpy(prev_port, this->wanted_port, sizeof(prev_port));
		memcpy(prev_route, this->wanted_route, sizeof(prev_route));

		snprintf(this->wanted_port, sizeof(this->wanted_port), "%s", dev->name);
		snprintf(this->wanted_route, sizeof(this->wanted_route), "%s", route);

		spa_log_info(this->log, NAME " route \"%s\" crosses Bluetooth - "
				"reopening the HAL stream", route);

		if ((res = hal_restart(this, resume)) >= 0) {
			DIAG(this, "route changed by reopening: %s -> %s", route, dev->name);
			return 0;
		}

		/* Never leave the node without a stream because a route did not
		 * work: go back to the one that was playing and open that again. A
		 * phone whose sound is gone until the next reboot is worse than a
		 * headset that did not take over. */
		spa_log_warn(this->log, NAME " route \"%s\" could not be opened (%s) - "
				"going back to \"%s\"", route, spa_strerror(res),
				prev_route[0] ? prev_route : "the default output");
		memcpy(this->wanted_port, prev_port, sizeof(prev_port));
		memcpy(this->wanted_route, prev_route, sizeof(prev_route));
		if (hal_restart(this, resume) < 0)
			spa_log_error(this->log, NAME " the way back failed too - "
					"this node has no stream now");
		return res;
	}

	snprintf(this->wanted_port, sizeof(this->wanted_port), "%s", dev->name);
	snprintf(this->wanted_route, sizeof(this->wanted_route), "%s", route);

	if (!this->stream) {
		spa_log_info(this->log, NAME " route \"%s\" remembered (HAL still closed)", dev->name);
		if (!this->capture)
			route_beside(this, route);
		return 0;
	}
	if (!usb_route_ready(dev)) {
		spa_log_info(this->log, NAME " route \"%s\" remembered until the HAL "
				"knows the USB card", dev->name);
		return 0;
	}

	if (this->capture)
		res = pa_droid_hw_set_input_device(this->stream, dev) ? 0 : -EIO;
	else if (!pa_droid_stream_is_primary(this->stream))
		return 0;   /* see hal_open(): only the primary stream routes */
	else
		res = pa_droid_stream_set_route(this->stream, dev);

	if (res < 0)
		spa_log_warn(this->log, NAME " route \"%s\" failed: %d", dev->name, res);
	else
		DIAG(this, "route changed: %s -> %s", route, dev->name);
	return res;
}

/* Which codec BlueZ negotiated on the Bluetooth link.
 *
 * The plugin cannot ask BlueZ - it has no connection to it. The WirePlumber
 * side knows, because it picks the headset's profile in the first place, and
 * it travels the same way a route does.
 *
 * The HAL takes it as a module parameter, so it has to be right BEFORE the
 * stream is opened. Changing it under an open Bluetooth stream therefore
 * reopens, exactly as a route change across Bluetooth does; outside Bluetooth
 * it is only remembered for the next open.
 */
static int apply_bt_wbs(struct impl *this, const char *value)
{
	bool on;

	if (spa_streq(value, "on") || spa_streq(value, "true") || spa_streq(value, "1"))
		on = true;
	else if (spa_streq(value, "off") || spa_streq(value, "false") || spa_streq(value, "0"))
		on = false;
	else {
		spa_log_warn(this->log, NAME " bt_wbs \"%s\" is neither on nor off", value);
		return -EINVAL;
	}

	snprintf(this->bt_wbs, sizeof(this->bt_wbs), "%s", on ? "on" : "off");
	DIAG(this, "Bluetooth codec: %s", on ? "wide-band (mSBC)" : "narrow-band (CVSD)");

	/* Only an open Bluetooth stream is actually encoding right now. */
	if (!this->stream || !this->open_is_bt ||
	    spa_streq(this->open_bt_wbs, this->bt_wbs))
		return 0;

	spa_log_info(this->log, NAME " the Bluetooth codec changed - "
			"reopening the HAL stream");
	return hal_restart(this, this->started);
}

/* The phone's microphone out of the call uplink, for an answering machine.
 *
 * During a cellular call the microphone never passes PipeWire - it goes
 * straight into the modem's DSP - and the modem's own mute (oFono
 * CallVolume, RIL setMute) is refused on this MediaTek with error 38. The
 * HAL has its own: Set_SpeechCall_UL_Mute ends in the speech driver's
 * SetUplinkSourceMute, which mutes the microphone source and leaves what
 * incall_music_uplink (droid-call-sink) mixes in on the line.
 *
 * Qualcomm's HAL (the Xperia) does not know that parameter and says nothing;
 * Android's own set_mic_mute is what mutes a call there (voice_set_mic_mute).
 *
 * Any node can carry it; the HAL module is shared. The answer goes back as
 * the node property droid.uplink-mute, and the end of the call clears it. */
static int hal_uplink_mute(pa_droid_hw_module *hw, bool on)
{
#ifdef DROID_QCOM
	return hw->device->set_mic_mute ? hw->device->set_mic_mute(hw->device, on) : -ENOSYS;
#else
	return pa_droid_set_parameters(hw, on ?
			"Set_SpeechCall_UL_Mute=1" : "Set_SpeechCall_UL_Mute=0");
#endif
}

static int apply_uplink_mute(struct impl *this, const char *value)
{
	pa_droid_hw_module *hw = this->hw ? this->hw : hw_module_keepalive;
	bool on;

	if (spa_streq(value, "on") || spa_streq(value, "true") || spa_streq(value, "1"))
		on = true;
	else if (spa_streq(value, "off") || spa_streq(value, "false") || spa_streq(value, "0"))
		on = false;
	else {
		spa_log_warn(this->log, NAME " uplink mute \"%s\" is neither on nor off", value);
		return -EINVAL;
	}

	if (hw == NULL || hal_uplink_mute(hw, on) < 0) {
		spa_log_warn(this->log, NAME " the HAL did not take the uplink mute (%s)",
				on ? "on" : "off");
		snprintf(this->uplink_mute_state, sizeof(this->uplink_mute_state), "failed");
	} else {
		uplink_muted = on;
		spa_log_info(this->log, NAME " call uplink mute %s", on ? "on" : "off");
		snprintf(this->uplink_mute_state, sizeof(this->uplink_mute_state),
				"%s", on ? "on" : "off");
	}
	this->info.change_mask |= SPA_NODE_CHANGE_MASK_PROPS;
	emit_node_info(this, false);
	return 0;
}

/* The modem's calls that are on, as it told them, one for each SIM (its vsid). */
static char modem_calls[2][64];

static void keep_modem_call(const char *kv)
{
	size_t i, vsid = strcspn(kv, ";") + 1;
	bool on = strstr(kv, "call_state=1") == NULL;       /* CALL_INACTIVE */

	if (!spa_strstartswith(kv, "vsid=") || strlen(kv) >= sizeof(modem_calls[0]))
		return;
	for (i = 0; i < SPA_N_ELEMENTS(modem_calls); i++)
		if (strncmp(modem_calls[i], kv, vsid) == 0)
			modem_calls[i][0] = '\0';
	for (i = 0; on && i < SPA_N_ELEMENTS(modem_calls); i++)
		if (modem_calls[i][0] == '\0') {
			strcpy(modem_calls[i], kv);
			break;
		}
}

/* The HAL forgets its calls when it leaves call mode, and a WirePlumber that
 * crashed in a call starts it from normal mode: tell it of them again. */
static void repeat_modem_calls(pa_droid_hw_module *hw)
{
	size_t i;

	for (i = 0; i < SPA_N_ELEMENTS(modem_calls); i++)
		if (modem_calls[i][0])
			pa_droid_set_parameters(hw, modem_calls[i]);
}

/* What the modem's side tells the HAL (module-sailfish, ril_method_call): on
 * Qualcomm "vsid=...;call_state=2", without which the HAL starts no call. */
static void apply_hal_parameters(struct impl *this, const char *kv)
{
	pa_droid_hw_module *hw = this->hw ? this->hw : hw_module_keepalive;

	keep_modem_call(kv);
	if (hw == NULL || pa_droid_set_parameters(hw, kv) < 0)
		spa_log_warn(this->log, NAME " the HAL did not take \"%s\"", kv);
	else
		spa_log_info(this->log, NAME " \"%s\" sent to the HAL", kv);
}

static void clear_uplink_mute(struct impl *this)
{
	pa_droid_hw_module *hw = this->hw ? this->hw : hw_module_keepalive;

	if (!uplink_muted || hw == NULL)
		return;
	if (hal_uplink_mute(hw, false) < 0) {
		spa_log_warn(this->log, NAME " call over, but the HAL did not take "
				"the uplink mute back");
		return;
	}
	uplink_muted = false;
	spa_log_info(this->log, NAME " call over - uplink mute off");
}

/* Volume during a call. No PCM flows through the graph while a call is up, so
 * the adapter's software gain has nothing to act on. The voice path's level
 * lives in the HAL and is set through set_voice_volume; PulseAudio's
 * droid-sink does the same in its call profile.
 *
 * The level may come before the call does - the mode and the level travel
 * separately - so it is kept and handed to the HAL when the call starts. */
static void send_voice_volume(struct impl *this)
{
	float vol = this->voice_volume;

	if (this->capture || !this->hw || !this->in_call || vol < 0.0f)
		return;   /* outside a call the HAL does nothing with it */

	pa_droid_hw_module_lock(this->hw);
	if (this->hw->device->set_voice_volume) {
		int r = this->hw->device->set_voice_volume(this->hw->device, vol);
		if (r < 0)
			spa_log_warn(this->log, NAME " voice volume %.2f rejected (%d)", vol, r);
		else
			DIAG(this, "voice volume: %.2f", vol);
	} else {
		spa_log_warn(this->log, NAME " HAL offers no set_voice_volume");
	}
	pa_droid_hw_module_unlock(this->hw);
}

static int apply_voice_volume(struct impl *this, const char *value)
{
	float vol;

	/* NOT atof(): in a locale that uses a comma as the decimal separator it
	 * does not read the dot - "0.343" became 0.00 and the voice level dropped
	 * to zero. spa_atof switches to the C locale internally. */
	if (!spa_atof(value, &vol)) {
		spa_log_warn(this->log, NAME " voice volume \"%s\" not readable", value);
		return -EINVAL;
	}
	this->voice_volume = SPA_CLAMP(vol, 0.0f, 1.0f);
	send_voice_volume(this);
	return 0;
}

/* Call mode. The mode belongs to the HAL module, not to the stream - but
 * pa_droid_hw_set_mode needs the primary output stream in order to route to
 * the speaker first and the earpiece afterwards when switching to
 * AUDIO_MODE_IN_CALL (some devices start the call wrong otherwise). That is
 * why the HAL is opened here if need be - PulseAudio does the same with a
 * virtual stream (voice_virtual_stream). */
/* Tell the HAL again which audio source we want.
 *
 * When a call starts the HAL takes the mix port's source for itself
 * ("overriding audio source mic with voice call") and does not give it back
 * when the call ends. Everything recording afterwards reads digital silence -
 * measured: 48000 samples, every one of them zero, against RMS 633 and 4287
 * distinct values from the same microphone a moment later. Nothing short of
 * reopening the stream fixed it, so the source has to be set again by hand. */
static void reapply_audio_source(struct impl *this)
{
	pa_sample_spec spec;
	pa_channel_map map;
	pa_proplist *pl;
	bool resume;

	if (!this->stream || !this->audio_source[0])
		return;

	spec.format = PA_SAMPLE_S16LE;
	spec.rate = this->port.have_format
		? this->port.current_format.info.raw.rate : DEFAULT_RATE;
	spec.channels = this->port.have_format
		? this->port.current_format.info.raw.channels : DEFAULT_CHANNELS;
	if (spec.channels == 1)
		pa_channel_map_init_mono(&map);
	else
		pa_channel_map_init_stereo(&map);

	/* Reconfiguring closes the HAL input stream and opens a new one, and
	 * pa_droid_stream_read takes no lock. The reader has to be out of the
	 * way first, or a call that ends while something records pulls the
	 * stream out from under a read() - a use-after-free inside the HAL, and
	 * PipeWire goes down with it. Stopped and started the way hal_restart()
	 * does it, clock included. */
	resume = this->started;
	if (resume) {
		timer_stop(this);
		writer_stop(this, false);
	}

	pl = pa_proplist_new();
	pa_proplist_sets(pl, EXT_PROP_AUDIO_SOURCE, audio_source(this));
	if (!pa_droid_stream_reconfigure_input(this->stream, &spec, &map, pl))
		spa_log_warn(this->log, NAME " audio source \"%s\" could not be restored",
				audio_source(this));
	else
		DIAG(this, "audio source back to %s", audio_source(this));
	pa_proplist_free(pl);

	/* The next start only starts the reader: it must know the channels. */
	if (!resume) {
		if (input_stream_alive(this))
			input_format_fits(this, &spec);
		return;
	}
	/* A reopen that failed twice leaves no stream at all. Reading from it
	 * would dereference NULL; staying stopped records silence until the
	 * next Suspend closes the rest and the next Start opens it afresh. */
	if (!input_stream_alive(this) || !input_format_fits(this, &spec)) {
		spa_log_error(this->log, NAME " the input did not come back after "
				"restoring the audio source - capture stays stopped");
		return;
	}
	if (writer_start(this) < 0 || timer_start(this) < 0)
		spa_log_error(this->log, NAME " capture could not be resumed after "
				"restoring the audio source");
}

static int apply_mode(struct impl *this, const char *mode)
{
	pa_droid_hw_module *hw;
	audio_mode_t m;
	bool was_call;
	int res;

	if (spa_streq(mode, "call"))
		m = AUDIO_MODE_IN_CALL;
	else if (spa_streq(mode, "communication"))
		m = AUDIO_MODE_IN_COMMUNICATION;
	else if (spa_streq(mode, "ringtone"))
		m = AUDIO_MODE_RINGTONE;
	else
		m = AUDIO_MODE_NORMAL;

	/* The mode itself is the playback node's business - it holds the primary
	 * output. The capture node only has to undo what the call did to its
	 * audio source, see reapply_audio_source(), and record from "voice
	 * communication" during a VoIP call, see audio_source(). A phone call
	 * leaves it alone: the HAL takes the source over by itself. */
	if (this->capture) {
		bool voip = m == AUDIO_MODE_IN_COMMUNICATION;
		bool changed = voip != this->voip;

		DIAG(this, "capture: audio mode %s", mode);
		this->voip = voip;
		this->call_mode = m == AUDIO_MODE_IN_CALL || voip;
		usb_follow(this, wanted_dev(this), true);
		if (m == AUDIO_MODE_NORMAL || (voip && changed))
			reapply_audio_source(this);
		/* Already connected (the playback side got there first): the
		 * microphone the policy chose can follow at once. */
		usb_route_self(this);
		usb_follow(this, wanted_dev(this), false);
		return 0;
	}

	if (m != AUDIO_MODE_NORMAL) {
		if ((res = hal_open(this)) < 0) {
			spa_log_warn(this->log, NAME " call mode: could not open the HAL");
			return res;
		}
		this->mode_holds_hal = true;
	}

	/* The mode belongs to the HAL module, not to our stream, and the module
	 * stays loaded for the life of the process (hw_module_keepalive). A
	 * stream torn down during the call - a format teardown, a reopen that
	 * failed - used to make "normal" a no-op here, and the HAL stayed in the
	 * call until the next one: capture could no longer start (the HAL hands
	 * out the call's mono voice tx), and the broken source, driving the
	 * echo-cancel group, stopped every sink with it, Bluetooth included. */
	hw = this->hw ? this->hw : hw_module_keepalive;
	if (!hw)
		return 0;   /* module never loaded, the HAL is still in its own mode */

	/* A call to USB: the HAL is told about the card before the call
	 * starts, as Android does when the headset is plugged in. */
	was_call = this->call_mode;
	this->call_mode = m == AUDIO_MODE_IN_CALL || m == AUDIO_MODE_IN_COMMUNICATION;
	usb_follow(this, wanted_dev(this), true);

	/* Before the mode goes back: the next call must not start muted. */
	if (m == AUDIO_MODE_NORMAL)
		clear_uplink_mute(this);

	if (!pa_droid_hw_set_mode(hw, m)) {
		spa_log_warn(this->log, NAME " audio mode \"%s\" rejected", mode);
		this->call_mode = was_call;
		usb_follow(this, wanted_dev(this), false);
		return -EIO;
	}
	this->in_call = m == AUDIO_MODE_IN_CALL;
	if (this->in_call)
		repeat_modem_calls(hw);
	send_voice_volume(this);

	/* On MediaTek "realcall" unlocks the real voice path in the DSP - and
	 * with it the DSP's echo cancellation. PulseAudio's card module sends it
	 * when switching to the call profile; we never ported that module, so we
	 * do it here. Only when the option is set - this particular MediaTek HAL
	 * rejects the parameter anyway (-22), it is apparently a Qualcomm legacy.
	 * The code stays for other devices. */
	if (pa_droid_option(hw, DM_OPTION_REALCALL)) {
		const char *param = this->in_call ? "realcall=on" : "realcall=off";
		if (pa_droid_set_parameters(hw, param) < 0)
			spa_log_warn(this->log, NAME " HAL rejects \"%s\"", param);
		else
			DIAG(this, "%s sent to the HAL", param);
	}
	DIAG(this, "audio mode: %s", mode);

	/* On entering a call the HAL routes to the earpiece by itself. The card
	 * knows nothing of that and still believes in its own route - switching
	 * to exactly that route later would then be a no-op, leaving HAL and card
	 * permanently out of step. Hence re-apply the route the device asked for
	 * last. */
	if (this->wanted_port[0] && this->stream &&
	    pa_droid_stream_is_primary(this->stream)) {
		dm_config_port *dev = dm_config_find_port(this->hw->enabled_module,
				this->wanted_port);
		if (dev && usb_route_ready(dev))
			pa_droid_stream_set_route(this->stream, dev);
	}

	/* Out of the call, or the call off USB: disconnect, give the card back. */
	usb_follow(this, wanted_dev(this), false);

	/* Call over and nothing to play: release the hardware again. */
	if (m == AUDIO_MODE_NORMAL && this->mode_holds_hal) {
		this->mode_holds_hal = false;
		if (!this->started)
			hal_close(this);
	}
	return 0;
}

/* Called by the device: switch the route to a named device port. While the
 * HAL is not open yet the request is only remembered and applied at the next
 * hal_open(). */
int droid_node_set_route(const char *mix_port, const char *route);

/* The lock stays held while the route is applied: impl_clear() takes it in
 * registry_remove() before the node is freed, so the node cannot go meanwhile.
 * apply_route() may take it again, in route_beside(): the lock is recursive. */
int droid_node_set_route(const char *mix_port, const char *route)
{
	int res = -ENOENT;
	unsigned i;

	pthread_mutex_lock(&registry.lock);
	for (i = 0; i < MAX_REG; i++) {
		if (registry.e[i].node && spa_streq(registry.e[i].mix_port, mix_port)) {
			res = apply_route(registry.e[i].node, route);
			break;
		}
	}
	pthread_mutex_unlock(&registry.lock);
	return res;
}


static void registry_add(struct impl *this)
{
	unsigned i;
	bool room = false;

	pthread_mutex_lock(&registry.lock);
	for (i = 0; i < MAX_REG; i++) {
		if (!registry.e[i].node) {
			registry.e[i].mix_port = this->mix_port_name;
			registry.e[i].node = this;
			room = true;
			break;
		}
	}
	pthread_mutex_unlock(&registry.lock);
	/* Full means this node cannot be reached by a route change from the
	 * device any more. It would keep playing, on whatever route it opened with,
	 * and every attempt to move it would be answered with -ENOENT by a
	 * lookup that simply does not know it. Not silently. */
	if (!room)
		spa_log_warn(this->log, NAME " more than %d nodes - \"%s\" cannot be "
				"reached by route changes", MAX_REG, this->mix_port_name);
}

static void registry_remove(struct impl *this)
{
	unsigned i;
	pthread_mutex_lock(&registry.lock);
	for (i = 0; i < MAX_REG; i++)
		if (registry.e[i].node == this)
			registry.e[i].node = NULL;
	pthread_mutex_unlock(&registry.lock);
}

static const struct spa_interface_info impl_interfaces[] = {
	{ SPA_TYPE_INTERFACE_Node, },
};

static int impl_enum_interface_info(const struct spa_handle_factory *factory,
		const struct spa_interface_info **info, uint32_t *index)
{
	spa_return_val_if_fail(factory != NULL && info != NULL && index != NULL, -EINVAL);
	if (*index >= SPA_N_ELEMENTS(impl_interfaces))
		return 0;
	*info = &impl_interfaces[(*index)++];
	return 1;
}

const struct spa_handle_factory droid_pcm_source_factory = {
	SPA_VERSION_HANDLE_FACTORY,
	.name = "api.droid.pcm.source",
	.info = NULL,
	.get_size = impl_get_size,
	.init = impl_init,
	.enum_interface_info = impl_enum_interface_info,
};

const struct spa_handle_factory droid_pcm_factory = {
	SPA_VERSION_HANDLE_FACTORY,
	.name = "api.droid.pcm",
	.info = NULL,
	.get_size = impl_get_size,
	.init = impl_init,
	.enum_interface_info = impl_enum_interface_info,
};
