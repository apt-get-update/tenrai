/* The phone's hardware for test/phone-sim.sh, as an LD_PRELOAD library.
 *
 * It stands in for Android's libhardware (hw_get_module_by_class) and the
 * audio HAL behind it, so the shipped libspa-droid.so runs as it is, with
 * Jolla's droid-util in it. Unlike spa-droid's own tests/hal-stub.c, which
 * replaces droid-util, the cut is at the HAL itself. It proves what Tenrai
 * asks of the HAL and how loud the sound is that reaches it. Its buffers,
 * answers and delays are the phone's, as recorded (halrec.sh): the JP2601's,
 * or with DROID_QCOM the Xperia 10 III's. What the chip then does with the
 * sound is not here.
 *
 * The Xperia's rules for a call come from Qualcomm's public source of its HAL
 * (git.codelinaro.org/clo/la/platform/hardware/qcom/audio, branch
 * LA.UM.9.12.c25, hal/); the recorded round agrees: its kernel opens
 * VoiceMMode1 on the modem's word, and closes it.
 *
 * Every request is one line in $SIM_LOG. Streams run at real speed, and the
 * peak level of an output is logged whenever it moves ("level").
 *
 * It also answers the evdev ioctls for the headset jack: the test puts a FIFO
 * at /dev/input/event0 and the state (0, 1 headphones, 2 headset) in
 * $SIM_JACK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>

#include <android-config.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>

#include "haltrace.h"

/* As the phone's HAL answers (test/phone-sim/hal-*.log, made by halrec.sh): its
 * buffers, and how long it takes over what is slow. */
#ifdef DROID_QCOM
#define FRAMES 192
#define LATENCY 8
#define VERSION AUDIO_DEVICE_API_VERSION_3_0
#define START_MS 834         /* opening the HAL */
#define CALL_MS 0            /* into a phone call */
#define CALL_END_MS 0
#define COMM_MS 45           /* into and out of an app's call */
#define ROUTE_MS 110         /* a running output to another device */
#define CALL_ROUTE_MS 215
#define SCO_ROUTE_MS 303
#define SCO_OPEN_MS 0
#define OPEN_MS 0
#define STANDBY_MS 25        /* a microphone that ran */
#define CLOSE_MS 154         /* an output that ran */
#define VOICE_MS 97          /* the modem's word: the call's voice starts */
#else
#define FRAMES 1024
#define LATENCY 42
#define FAST_FRAMES 256      /* the low-latency output */
#define FAST_LATENCY 10
#define VERSION AUDIO_DEVICE_API_VERSION_2_0
#define START_MS 21
#define CALL_MS 190
#define CALL_END_MS 320
#define COMM_MS 15
#define ROUTE_MS 120
#define CALL_ROUTE_MS 260
#define SCO_ROUTE_MS CALL_ROUTE_MS
#define SCO_OPEN_MS 190
#define OPEN_MS 7
#define STANDBY_MS 40
#define CLOSE_MS 50
#endif
#define IN_FRAMES 960
#define MIC_LEVEL 8192       /* what the microphone hears: a square wave */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static audio_mode_t mode;
static unsigned call_epoch;  /* counts the calls, see in_read */

/* The HAL's own time; its other calls wait too, as there. */
static void busy(unsigned ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000L };

	nanosleep(&t, NULL);
}

/* --- streams --- */

struct pace { struct timespec next; };

/* A HAL takes and gives audio at the speed of its clock. */
static void pace(struct pace *p, unsigned frames, unsigned rate)
{
	struct timespec now;
	long ns;

	clock_gettime(CLOCK_MONOTONIC, &now);
	if (p->next.tv_sec == 0 || now.tv_sec > p->next.tv_sec + 1)
		p->next = now;
	ns = p->next.tv_nsec + (long) ((long long) frames * 1000000000 / rate);
	p->next.tv_sec += ns / 1000000000;
	p->next.tv_nsec = ns % 1000000000;
	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &p->next, NULL);
}

struct out {
	struct audio_stream_out s;   /* first: the HAL hands out this pointer */
	int id;
	unsigned rate, channels, frames, latency;
	audio_channel_mask_t mask;
	struct pace pace;
	int peak;
	unsigned seen;               /* frames in this level window */
	double level;                /* dB, as last logged */
};

struct in {
	struct audio_stream_in s;
	int id;
	unsigned rate, channels, epoch, phase;
	audio_channel_mask_t mask;
	struct pace pace;
};

static uint32_t out_rate(const struct audio_stream *s) { return ((const struct out *) s)->rate; }
static uint32_t in_rate(const struct audio_stream *s) { return ((const struct in *) s)->rate; }
static size_t out_size(const struct audio_stream *s) { return ((const struct out *) s)->frames * 2 * ((const struct out *) s)->channels; }
static size_t in_size(const struct audio_stream *s) { return IN_FRAMES * 2 * ((const struct in *) s)->channels; }
static audio_channel_mask_t out_mask(const struct audio_stream *s) { return ((const struct out *) s)->mask; }
static audio_channel_mask_t in_mask(const struct audio_stream *s) { return ((const struct in *) s)->mask; }
static audio_format_t s16(const struct audio_stream *s) { (void) s; return AUDIO_FORMAT_PCM_16_BIT; }
static int stream_params(struct audio_stream *s, const char *kv) { (void) s; note("stream-param %s", kv); return 0; }
static char *no_params(const struct audio_stream *s, const char *k) { (void) s; (void) k; return strdup(""); }
static uint32_t out_latency(const struct audio_stream_out *s) { return ((const struct out *) s)->latency; }

/* Accepted and without effect, as measured on the JP2601 (droid-pcm.c). The
 * Xperia's would work, so a call to it would be a second volume: it is told. */
static int out_volume(struct audio_stream_out *s, float l, float r)
{
	(void) r;
#ifdef DROID_QCOM
	note("stream-volume %d %.3f", ((struct out *) s)->id, l);
#else
	(void) s; (void) l;
#endif
	return 0;
}

static void set_level(struct out *o, double db)
{
	if (fabs(db - o->level) < 0.5)
		return;
	o->level = db;
	note("level %d %.1f", o->id, db);
}

static int out_standby(struct audio_stream *s) { set_level((struct out *) s, -120.0); return 0; }
static int in_standby(struct audio_stream *s)
{
	struct in *n = (struct in *) s;

	if (n->pace.next.tv_sec)
		busy(STANDBY_MS);
	n->pace.next.tv_sec = 0;
	return 0;
}

static ssize_t out_write(struct audio_stream_out *s, const void *buf, size_t bytes)
{
	struct out *o = (struct out *) s;
	const int16_t *p = buf;
	size_t i;

	for (i = 0; i < bytes / 2; i++)
		if (abs(p[i]) > o->peak)
			o->peak = abs(p[i]);
	o->seen += bytes / 2 / o->channels;
	if (o->seen >= o->rate / 10) {
		set_level(o, o->peak ? 20.0 * log10(o->peak / 32768.0) : -120.0);
		o->seen = 0;
		o->peak = 0;
	}
	pace(&o->pace, bytes / 2 / o->channels, o->rate);
	return bytes;
}

/* A cellular call takes the microphone's audio source and never gives it
 * back: a stream that was open in a call reads digital silence until it is
 * opened again (measured on the JP2601, droid-pcm.c reapply_audio_source). */
static ssize_t in_read(struct audio_stream_in *s, void *buf, size_t bytes)
{
	struct in *n = (struct in *) s;
	int16_t *p = buf;
	bool taken;
	size_t i;

	pthread_mutex_lock(&lock);
#ifdef DROID_QCOM
	taken = false;
#else
	taken = mode == AUDIO_MODE_IN_CALL || n->epoch != call_epoch;
#endif
	pthread_mutex_unlock(&lock);
	for (i = 0; i < bytes / 2; i++)
		p[i] = taken ? 0 : (n->phase++ / (48 * n->channels)) & 1 ? MIC_LEVEL : -MIC_LEVEL;
	pace(&n->pace, bytes / 2 / n->channels, n->rate);
	return bytes;
}

/* --- the device --- */

static int ok(const struct audio_hw_device *d) { (void) d; return 0; }

static int voice_volume(struct audio_hw_device *d, float v)
{
	(void) d;
	note("voice-volume %.3f", v);
	return 0;
}

#ifdef DROID_QCOM
/* A phone call's voice. The HAL starts it when three things have come, in any
 * order: call mode, a route on the primary output (output_drives_call), and the
 * modem's "vsid=...;call_state=2" (voice_extn.c). Leaving call mode ends it. */
static const char *const vsids[] = { "297816064", "299651072" };   /* VOICEMMODE1, VOICEMMODE2: a SIM each */
static struct {
	int primary;                 /* the primary output's id, 0: none open */
	audio_devices_t device;      /* where it goes */
	bool in_call;                /* a route has come in call mode */
	bool wanted[2], active[2];
} voice;

/* lock held */
static void update_calls(void)
{
	for (int i = 0; i < 2; i++) {
		bool on = voice.wanted[i];

		if (on != voice.active[i])
			busy(VOICE_MS);
		if (on != voice.active[i])
			note(on ? "voice-start %d %s" : "voice-stop %d", i, device_name(voice.device));
		voice.active[i] = on;
	}
}

static void voice_route(int id, audio_devices_t dev)
{
	pthread_mutex_lock(&lock);
	if (id == voice.primary) {
		voice.device = dev;
		if (voice.active[0] || voice.active[1]) {
			note("voice-route %s", device_name(dev));
		} else if (mode == AUDIO_MODE_IN_CALL) {
			voice.in_call = true;
			update_calls();
		}
	}
	pthread_mutex_unlock(&lock);
}

static int voice_params(const char *kv)
{
	char vsid[16];
	int state, i, r = -EINVAL;

	if (strncmp(kv, "vsid=", 5))
		return 0;
	if (sscanf(kv, "vsid=%15[0-9];call_state=%d", vsid, &state) != 2 || state < 1 || state > 4)
		return r;
	pthread_mutex_lock(&lock);
	for (i = 0; i < 2; i++) {
		if (strcmp(vsid, vsids[i]))
			continue;
		voice.wanted[i] = state != 1;
		if (voice.active[0] || voice.active[1] || voice.in_call)
			update_calls();
		r = 0;
	}
	pthread_mutex_unlock(&lock);
	return r;
}
#endif

static int set_mode(struct audio_hw_device *d, audio_mode_t m)
{
	audio_mode_t was;

	(void) d;
	pthread_mutex_lock(&lock);
	was = mode;
	if (m == AUDIO_MODE_IN_CALL && mode != m)
		call_epoch++;
	mode = m;
#ifdef DROID_QCOM
	if (m != AUDIO_MODE_IN_CALL && voice.in_call) {
		voice.in_call = voice.wanted[0] = voice.wanted[1] = false;
		update_calls();
	}
#endif
	pthread_mutex_unlock(&lock);
	if (m != was)
		busy(m == AUDIO_MODE_IN_CALL ? CALL_MS : was == AUDIO_MODE_IN_CALL ? CALL_END_MS : COMM_MS);
	note("mode %s", mode_name(m));
	return 0;
}

static int mic_mute(struct audio_hw_device *d, bool on) { (void) d; note("mic-mute %d", on); return 0; }
static int get_mic_mute(const struct audio_hw_device *d, bool *on) { (void) d; *on = false; return 0; }
static int params(struct audio_hw_device *d, const char *kv)
{
	(void) d;
	note("param %s", kv);
#ifdef DROID_QCOM
	return voice_params(kv);
#else
	return 0;
#endif
}
static char *get_params(const struct audio_hw_device *d, const char *k) { (void) d; (void) k; return strdup(""); }

static audio_devices_t routed[64];   /* where each output goes */

static int open_out(struct audio_hw_device *d, audio_io_handle_t handle, audio_devices_t dev,
		audio_output_flags_t flags, struct audio_config *c, struct audio_stream_out **res,
		const char *address)
{
	struct out *o = calloc(1, sizeof(*o));

	(void) d; (void) address;
	if (!o)
		return -ENOMEM;
#ifdef DROID_QCOM
	if (flags & AUDIO_OUTPUT_FLAG_PRIMARY) {
		if (voice.primary) {
			note("primary-twice");
			free(o);
			return -EEXIST;
		}
		voice.primary = handle;
		voice.device = dev;
	}
#endif
	o->id = handle;
	o->frames = FRAMES;
	o->latency = LATENCY;
#ifdef FAST_FRAMES
	if ((flags & AUDIO_OUTPUT_FLAG_FAST) && !(flags & AUDIO_OUTPUT_FLAG_PRIMARY)) {
		o->frames = FAST_FRAMES;
		o->latency = FAST_LATENCY;
	}
#endif
	o->rate = c->sample_rate;
	o->mask = c->channel_mask;
	o->channels = audio_channel_count_from_out_mask(c->channel_mask);
	o->level = -120.0;
	routed[handle % 64] = dev;
	o->s.common.get_sample_rate = out_rate;
	o->s.common.get_buffer_size = out_size;
	o->s.common.get_channels = out_mask;
	o->s.common.get_format = s16;
	o->s.common.standby = out_standby;
	o->s.common.set_parameters = stream_params;
	o->s.common.get_parameters = no_params;
	o->s.get_latency = out_latency;
	o->s.set_volume = out_volume;
	o->s.write = out_write;
	*res = &o->s;
	busy(device_name(dev)[0] == 's' && device_name(dev)[1] == 'c' ? SCO_OPEN_MS : OPEN_MS);
	note("open-out %d %s %s rate=%u mask=%#x buffer=%zu latency=%u", o->id, port_name(flags),
			device_name(dev), o->rate, (unsigned) o->mask, out_size(&o->s.common), out_latency(&o->s));
	return 0;
}

static void close_out(struct audio_hw_device *d, struct audio_stream_out *s)
{
	(void) d;
#ifdef DROID_QCOM
	if (((struct out *) s)->id == voice.primary)
		voice.primary = 0;
#endif
	if (((struct out *) s)->pace.next.tv_sec)
		busy(CLOSE_MS);
	note("close-out %d", ((struct out *) s)->id);
	free(s);
}

static int open_in(struct audio_hw_device *d, audio_io_handle_t handle, audio_devices_t dev,
		struct audio_config *c, struct audio_stream_in **res, audio_input_flags_t flags,
		const char *address, audio_source_t source)
{
	struct in *n = calloc(1, sizeof(*n));

	(void) d; (void) flags; (void) address;
	if (!n)
		return -ENOMEM;
	n->id = handle;
	n->rate = c->sample_rate;
	n->mask = c->channel_mask;
	n->channels = audio_channel_count_from_in_mask(c->channel_mask);
	pthread_mutex_lock(&lock);
	n->epoch = call_epoch;
	pthread_mutex_unlock(&lock);
	n->s.common.get_sample_rate = in_rate;
	n->s.common.get_buffer_size = in_size;
	n->s.common.get_channels = in_mask;
	n->s.common.get_format = s16;
	n->s.common.standby = in_standby;
	n->s.common.set_parameters = stream_params;
	n->s.common.get_parameters = no_params;
	n->s.read = in_read;
	*res = &n->s;
	busy(OPEN_MS);
	note("open-in %d %s source=%d rate=%u mask=%#x buffer=%zu", n->id, device_name(dev), (int) source,
			n->rate, (unsigned) n->mask, in_size(&n->s.common));
	return 0;
}

static void close_in(struct audio_hw_device *d, struct audio_stream_in *s)
{
	(void) d;
	note("close-in %d", ((struct in *) s)->id);
	free(s);
}

static int patch(struct audio_hw_device *d, unsigned ns, const struct audio_port_config *src,
		unsigned nk, const struct audio_port_config *snk, audio_patch_handle_t *handle)
{
	static int next;

	(void) d;
	if (ns != 1 || nk != 1)
		return -EINVAL;
	*handle = __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
	if (src->type == AUDIO_PORT_TYPE_MIX) {
		if (routed[src->ext.mix.handle % 64] != snk->ext.device.type)
			busy(mode != AUDIO_MODE_IN_CALL ? ROUTE_MS :
					strcmp(device_name(snk->ext.device.type), "sco") ? CALL_ROUTE_MS : SCO_ROUTE_MS);
		routed[src->ext.mix.handle % 64] = snk->ext.device.type;
		note("patch-out %d %s", src->ext.mix.handle, device_name(snk->ext.device.type));
#ifdef DROID_QCOM
		voice_route(src->ext.mix.handle, snk->ext.device.type);
#endif
	}
	else
		note("patch-in %d %s source=%d", snk->ext.mix.handle,
				device_name(src->ext.device.type), (int) snk->ext.mix.usecase.source);
	return 0;
}

static int unpatch(struct audio_hw_device *d, audio_patch_handle_t h) { (void) d; (void) h; return 0; }

static int device_close(struct hw_device_t *d) { (void) d; note("close"); return 0; }

static struct audio_hw_device device = {
	.common = { .tag = HARDWARE_DEVICE_TAG, .version = VERSION,
		.close = device_close },
	.init_check = ok,
	.set_voice_volume = voice_volume,
	.set_mode = set_mode,
	.set_mic_mute = mic_mute,
	.get_mic_mute = get_mic_mute,
	.set_parameters = params,
	.get_parameters = get_params,
	.open_output_stream = open_out,
	.close_output_stream = close_out,
	.open_input_stream = open_in,
	.close_input_stream = close_in,
	.create_audio_patch = patch,
	.release_audio_patch = unpatch,
};

static int module_open(const struct hw_module_t *m, const char *id, struct hw_device_t **res)
{
	(void) m; (void) id;
	busy(START_MS);
	note("open");
	*res = &device.common;
	return 0;
}

static struct hw_module_methods_t methods = { .open = module_open };
static struct hw_module_t module = { .tag = HARDWARE_MODULE_TAG, .id = AUDIO_HARDWARE_MODULE_ID,
	.name = "Tenrai phone-sim", .methods = &methods };

int hw_get_module_by_class(const char *class_id, const char *inst, const struct hw_module_t **res)
{
	if (strcmp(class_id, AUDIO_HARDWARE_MODULE_ID) || !inst || strcmp(inst, "primary"))
		return -ENOENT;
	module.methods = &methods;
	*res = &module;
	return 0;
}

/* --- the jack --- */

#define SET_BIT(p, len, bit) do { if ((bit) / 8 < (len)) ((unsigned char *) (p))[(bit) / 8] |= 1 << ((bit) % 8); } while (0)

int ioctl(int fd, unsigned long req, ...)
{
	const char *path = getenv("SIM_JACK");
	size_t len = _IOC_SIZE(req);
	char state = '0';
	va_list ap;
	void *arg;
	int f;

	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	if (!path || _IOC_TYPE(req) != 'E')
		return syscall(SYS_ioctl, fd, req, arg);

	memset(arg, 0, len);
	if (_IOC_NR(req) == _IOC_NR(EVIOCGBIT(0, 0))) {
		SET_BIT(arg, len, EV_SW);
	} else if (_IOC_NR(req) == _IOC_NR(EVIOCGBIT(EV_SW, 0))) {
		SET_BIT(arg, len, SW_HEADPHONE_INSERT);
		SET_BIT(arg, len, SW_MICROPHONE_INSERT);
	} else if (_IOC_NR(req) == _IOC_NR(EVIOCGSW(0))) {
		if ((f = open(path, O_RDONLY | O_CLOEXEC)) >= 0) {
			if (read(f, &state, 1) != 1)
				state = '0';
			close(f);
		}
		if (state != '0')
			SET_BIT(arg, len, SW_HEADPHONE_INSERT);
		if (state == '2')
			SET_BIT(arg, len, SW_MICROPHONE_INSERT);
	} else {
		errno = ENOTTY;
		return -1;
	}
	return len;
}
