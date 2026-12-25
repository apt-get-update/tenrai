/* The phone's hardware for test/phone-sim.sh, as an LD_PRELOAD library.
 *
 * It stands in for Android's libhardware (hw_get_module_by_class) and the
 * audio HAL behind it, so the shipped libspa-droid.so runs as it is, with
 * Jolla's droid-util in it. Unlike spa-droid's own tests/hal-stub.c, which
 * replaces droid-util, the cut is at the HAL itself. What it proves is what
 * Tenrai asks of the HAL and how loud the sound is that reaches it; nothing
 * about the real HAL.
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

#define FRAMES 1024          /* a HAL buffer: 21 ms at 48 kHz */
#define MIC_LEVEL 8192       /* what the microphone hears: a square wave */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static audio_mode_t mode;
static unsigned call_epoch;  /* counts the calls, see in_read */

static void note(const char *fmt, ...)
{
	const char *path = getenv("SIM_LOG");
	struct timespec ts;
	char line[512];
	va_list ap;
	int n, fd;

	if (!path)
		return;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	n = snprintf(line, sizeof(line), "%ld.%03ld hal ", (long) ts.tv_sec, ts.tv_nsec / 1000000);
	va_start(ap, fmt);
	n += vsnprintf(line + n, sizeof(line) - n - 1, fmt, ap);
	va_end(ap);
	if (n > (int) sizeof(line) - 2)
		n = sizeof(line) - 2;
	line[n++] = '\n';
	/* One write, so the lines of two processes do not mix. */
	if ((fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC)) >= 0) {
		if (write(fd, line, n) < 0)
			perror("halsim");
		close(fd);
	}
}

static const char *device_name(audio_devices_t d)
{
	static __thread char hex[16];

	switch ((uint32_t) d) {
	case AUDIO_DEVICE_OUT_EARPIECE: return "earpiece";
	case AUDIO_DEVICE_OUT_SPEAKER: return "speaker";
	case AUDIO_DEVICE_OUT_WIRED_HEADSET: return "headset";
	case AUDIO_DEVICE_OUT_WIRED_HEADPHONE: return "headphone";
	case AUDIO_DEVICE_OUT_BLUETOOTH_SCO:
	case AUDIO_DEVICE_OUT_BLUETOOTH_SCO_HEADSET: return "sco";
	case AUDIO_DEVICE_OUT_TELEPHONY_TX: return "telephony-tx";
	case AUDIO_DEVICE_IN_BUILTIN_MIC: return "mic";
	case AUDIO_DEVICE_IN_WIRED_HEADSET: return "headset-mic";
	case AUDIO_DEVICE_IN_BLUETOOTH_SCO_HEADSET: return "sco-mic";
	case AUDIO_DEVICE_IN_VOICE_CALL: return "voice-call";
	}
	snprintf(hex, sizeof(hex), "%#x", (unsigned) d);
	return hex;
}

static const char *port_name(uint32_t flags)
{
	return flags & AUDIO_OUTPUT_FLAG_PRIMARY ? "primary" :
		flags & AUDIO_OUTPUT_FLAG_FAST ? "fast" :
		flags & AUDIO_OUTPUT_FLAG_VOIP_RX ? "voip" :
		flags & AUDIO_OUTPUT_FLAG_INCALL_MUSIC ? "uplink" : "other";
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
	unsigned rate, channels;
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
static size_t out_size(const struct audio_stream *s) { return FRAMES * 2 * ((const struct out *) s)->channels; }
static size_t in_size(const struct audio_stream *s) { return FRAMES * 2 * ((const struct in *) s)->channels; }
static audio_channel_mask_t out_mask(const struct audio_stream *s) { return ((const struct out *) s)->mask; }
static audio_channel_mask_t in_mask(const struct audio_stream *s) { return ((const struct in *) s)->mask; }
static audio_format_t s16(const struct audio_stream *s) { (void) s; return AUDIO_FORMAT_PCM_16_BIT; }
static int stream_params(struct audio_stream *s, const char *kv) { (void) s; note("stream-param %s", kv); return 0; }
static char *no_params(const struct audio_stream *s, const char *k) { (void) s; (void) k; return strdup(""); }
static uint32_t out_latency(const struct audio_stream_out *s) { (void) s; return 42; }

/* Accepted and without effect, as measured on the JP2601 (droid-pcm.c). */
static int out_volume(struct audio_stream_out *s, float l, float r) { (void) s; (void) l; (void) r; return 0; }

static void set_level(struct out *o, double db)
{
	if (fabs(db - o->level) < 0.5)
		return;
	o->level = db;
	note("level %d %.1f", o->id, db);
}

static int out_standby(struct audio_stream *s) { set_level((struct out *) s, -120.0); return 0; }
static int in_standby(struct audio_stream *s) { (void) s; return 0; }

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
	taken = mode == AUDIO_MODE_IN_CALL || n->epoch != call_epoch;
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

static int set_mode(struct audio_hw_device *d, audio_mode_t m)
{
	(void) d;
	pthread_mutex_lock(&lock);
	if (m == AUDIO_MODE_IN_CALL && mode != m)
		call_epoch++;
	mode = m;
	pthread_mutex_unlock(&lock);
	note("mode %s", m == AUDIO_MODE_NORMAL ? "normal" : m == AUDIO_MODE_IN_CALL ? "call" :
			m == AUDIO_MODE_IN_COMMUNICATION ? "communication" : "other");
	return 0;
}

static int mic_mute(struct audio_hw_device *d, bool on) { (void) d; note("mic-mute %d", on); return 0; }
static int get_mic_mute(const struct audio_hw_device *d, bool *on) { (void) d; *on = false; return 0; }
static int params(struct audio_hw_device *d, const char *kv) { (void) d; note("param %s", kv); return 0; }
static char *get_params(const struct audio_hw_device *d, const char *k) { (void) d; (void) k; return strdup(""); }

static int open_out(struct audio_hw_device *d, audio_io_handle_t handle, audio_devices_t dev,
		audio_output_flags_t flags, struct audio_config *c, struct audio_stream_out **res,
		const char *address)
{
	struct out *o = calloc(1, sizeof(*o));

	(void) d; (void) address;
	if (!o)
		return -ENOMEM;
	o->id = handle;
	o->rate = c->sample_rate;
	o->mask = c->channel_mask;
	o->channels = audio_channel_count_from_out_mask(c->channel_mask);
	o->level = -120.0;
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
	note("open-out %d %s %s", o->id, port_name(flags), device_name(dev));
	return 0;
}

static void close_out(struct audio_hw_device *d, struct audio_stream_out *s)
{
	(void) d;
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
	note("open-in %d %s source=%d", n->id, device_name(dev), (int) source);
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
	if (src->type == AUDIO_PORT_TYPE_MIX)
		note("patch-out %d %s", src->ext.mix.handle, device_name(snk->ext.device.type));
	else
		note("patch-in %d %s source=%d", snk->ext.mix.handle,
				device_name(src->ext.device.type), (int) snk->ext.mix.usecase.source);
	return 0;
}

static int unpatch(struct audio_hw_device *d, audio_patch_handle_t h) { (void) d; (void) h; return 0; }

static int device_close(struct hw_device_t *d) { (void) d; note("close"); return 0; }

static struct audio_hw_device device = {
	.common = { .tag = HARDWARE_DEVICE_TAG, .version = AUDIO_DEVICE_API_VERSION_3_2,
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
