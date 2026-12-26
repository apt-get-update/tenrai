/* What the phone's real audio HAL answers: an LD_PRELOAD library for
 * test/phone-sim/halrec.sh, at the same cut as the fake one (halsim.c). It
 * passes every call on and logs it to $SIM_LOG with the answer and the time
 * it took. Of the microphone it logs only whether there was any sound. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <android-config.h>
#include <hardware/audio.h>
#include <hardware/hardware.h>

#include "haltrace.h"

/* The HAL's own functions. Its objects keep their place (it finds its data
 * around them): only the pointers in them change. */
static struct audio_hw_device real;
static struct audio_stream_out real_out;
static struct audio_stream_in real_in;

#define STREAMS 16
static struct stream {
	const void *s;
	int id;
	unsigned rate, frame;        /* bytes per frame */
	long long frames, start;
	int sound;
} streams[STREAMS];

static long long now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static struct stream *of(const void *s)
{
	for (int i = 0; i < STREAMS; i++)
		if (streams[i].s == s)
			return &streams[i];
	return &streams[STREAMS - 1];
}

#define TIMED(call) ({ long long t0 = now_us(); __typeof__(call) r_ = (call); took = (now_us() - t0) / 1000; r_; })

static void moved(struct stream *t, const char *what)
{
	long long us = now_us() - t->start;

	if (t->frames)
		note("%s %d frames %lld in %lld ms%s", what, t->id, t->frames, us / 1000,
				what[0] == 'r' ? t->sound ? " sound" : " zeros" : "");
	t->frames = 0;
	t->sound = 0;
}

static ssize_t out_write(struct audio_stream_out *s, const void *buf, size_t n)
{
	struct stream *t = of(s);
	long long t0 = now_us();
	ssize_t r = real_out.write(s, buf, n);

	if (!t->frames)
		t->start = t0;
	if (r > 0)
		t->frames += r / t->frame;
	else
		note("write %d = %zd", t->id, r);
	return r;
}

static ssize_t in_read(struct audio_stream_in *s, void *buf, size_t n)
{
	struct stream *t = of(s);
	long long t0 = now_us();
	ssize_t r = real_in.read(s, buf, n);

	if (!t->frames)
		t->start = t0;
	if (r <= 0)
		note("read %d = %zd", t->id, r);
	for (ssize_t i = 0; i < r / 2 && !t->sound; i++)
		t->sound = ((int16_t *) buf)[i] != 0;
	if (r > 0)
		t->frames += r / t->frame;
	return r;
}

static int out_standby(struct audio_stream *s)
{
	long took;
	int r;

	moved(of(s), "wrote");
	r = TIMED(real_out.common.standby(s));
	note("standby %d = %d %ldms", of(s)->id, r, took);
	return r;
}

static int in_standby(struct audio_stream *s)
{
	long took;
	int r;

	moved(of(s), "read");
	r = TIMED(real_in.common.standby(s));
	note("standby %d = %d %ldms", of(s)->id, r, took);
	return r;
}

static int out_params(struct audio_stream *s, const char *kv)
{
	int r = real_out.common.set_parameters(s, kv);

	note("stream-param %s = %d", kv, r);
	return r;
}

static int in_params(struct audio_stream *s, const char *kv)
{
	int r = real_in.common.set_parameters(s, kv);

	note("stream-param %s = %d", kv, r);
	return r;
}

static void add(const void *s, int id, unsigned rate, unsigned channels)
{
	struct stream *t = of(NULL);

	*t = (struct stream) { .s = s, .id = id, .rate = rate, .frame = 2 * channels };
}

static int open_out(struct audio_hw_device *d, audio_io_handle_t h, audio_devices_t dev,
		audio_output_flags_t flags, struct audio_config *c, struct audio_stream_out **res,
		const char *address)
{
	long took;
	int r = TIMED(real.open_output_stream(d, h, dev, flags, c, res, address));
	struct audio_stream_out *s = *res;

	if (r || !s) {
		note("open-out %d %s %s = %d %ldms", h, port_name(flags), device_name(dev), r, took);
		return r;
	}
	note("open-out %d %s %s = %d %ldms rate=%u mask=%#x buffer=%zu latency=%u", h, port_name(flags),
			device_name(dev), r, took, s->common.get_sample_rate(&s->common),
			(unsigned) s->common.get_channels(&s->common), s->common.get_buffer_size(&s->common),
			s->get_latency(s));
	add(s, h, s->common.get_sample_rate(&s->common),
			audio_channel_count_from_out_mask(s->common.get_channels(&s->common)));
	if (s->write != out_write) {
		real_out = *s;
		s->write = out_write;
		s->common.standby = out_standby;
		s->common.set_parameters = out_params;
	}
	return r;
}

static int open_in(struct audio_hw_device *d, audio_io_handle_t h, audio_devices_t dev,
		struct audio_config *c, struct audio_stream_in **res, audio_input_flags_t flags,
		const char *address, audio_source_t source)
{
	long took;
	int r = TIMED(real.open_input_stream(d, h, dev, c, res, flags, address, source));
	struct audio_stream_in *s = *res;

	if (r || !s) {
		note("open-in %d %s source=%d = %d %ldms", h, device_name(dev), (int) source, r, took);
		return r;
	}
	note("open-in %d %s source=%d = %d %ldms rate=%u mask=%#x buffer=%zu", h, device_name(dev),
			(int) source, r, took, s->common.get_sample_rate(&s->common),
			(unsigned) s->common.get_channels(&s->common), s->common.get_buffer_size(&s->common));
	add(s, h, s->common.get_sample_rate(&s->common),
			audio_channel_count_from_in_mask(s->common.get_channels(&s->common)));
	if (s->read != in_read) {
		real_in = *s;
		s->read = in_read;
		s->common.standby = in_standby;
		s->common.set_parameters = in_params;
	}
	return r;
}

static void close_out(struct audio_hw_device *d, struct audio_stream_out *s)
{
	int id = of(s)->id;
	long long t0 = now_us();

	moved(of(s), "wrote");
	of(s)->s = NULL;
	real.close_output_stream(d, s);
	note("close-out %d %lldms", id, (now_us() - t0) / 1000);
}

static void close_in(struct audio_hw_device *d, struct audio_stream_in *s)
{
	int id = of(s)->id;
	long long t0 = now_us();

	moved(of(s), "read");
	of(s)->s = NULL;
	real.close_input_stream(d, s);
	note("close-in %d %lldms", id, (now_us() - t0) / 1000);
}

static int set_mode(struct audio_hw_device *d, audio_mode_t m)
{
	long took;
	int r = TIMED(real.set_mode(d, m));

	note("mode %s = %d %ldms", mode_name(m), r, took);
	return r;
}

static int voice_volume(struct audio_hw_device *d, float v)
{
	int r = real.set_voice_volume(d, v);

	note("voice-volume %.3f = %d", v, r);
	return r;
}

static int mic_mute(struct audio_hw_device *d, bool on)
{
	int r = real.set_mic_mute(d, on);

	note("mic-mute %d = %d", on, r);
	return r;
}

static int set_params(struct audio_hw_device *d, const char *kv)
{
	long took;
	int r = TIMED(real.set_parameters(d, kv));

	note("param %s = %d %ldms", kv, r, took);
	return r;
}

static char *get_params(const struct audio_hw_device *d, const char *k)
{
	char *r = real.get_parameters(d, k);

	note("get-param %s = %s", k, r ? r : "NULL");
	return r;
}

static int patch(struct audio_hw_device *d, unsigned ns, const struct audio_port_config *src,
		unsigned nk, const struct audio_port_config *snk, audio_patch_handle_t *handle)
{
	long took;
	int r = TIMED(real.create_audio_patch(d, ns, src, nk, snk, handle));

	if (ns == 1 && nk == 1 && src->type == AUDIO_PORT_TYPE_MIX)
		note("patch-out %d %s = %d %ldms", src->ext.mix.handle,
				device_name(snk->ext.device.type), r, took);
	else if (ns == 1 && nk == 1)
		note("patch-in %d %s source=%d = %d %ldms", snk->ext.mix.handle,
				device_name(src->ext.device.type), (int) snk->ext.mix.usecase.source, r, took);
	return r;
}

static const struct hw_module_t *module;     /* the HAL's */

static int module_open(const struct hw_module_t *m, const char *id, struct hw_device_t **dev)
{
	struct audio_hw_device *d;
	long took;
	int r = TIMED(module->methods->open(module, id, dev));

	(void) m;
	if (r) {
		note("open = %d %ldms", r, took);
		return r;
	}
	d = (struct audio_hw_device *) *dev;
	note("open = %d %ldms version=%#x", r, took, (unsigned) d->common.version);
	if (d->set_mode == set_mode)
		return r;
	real = *d;
	d->open_output_stream = open_out;
	d->close_output_stream = close_out;
	d->open_input_stream = open_in;
	d->close_input_stream = close_in;
	d->set_mode = set_mode;
	d->set_voice_volume = voice_volume;
	d->set_mic_mute = mic_mute;
	d->set_parameters = set_params;
	d->get_parameters = get_params;
	d->create_audio_patch = patch;
	return r;
}

int hw_get_module_by_class(const char *class_id, const char *inst, const struct hw_module_t **res)
{
	static struct hw_module_methods_t methods = { .open = module_open };
	static struct hw_module_t ours;
	int (*get)(const char *, const char *, const struct hw_module_t **) = NULL;
	void *lib = dlopen("libhardware.so.2", RTLD_NOW);
	int r;

	if (lib)
		get = (__typeof__(get)) dlsym(lib, "hw_get_module_by_class");
	if (!get)
		return -ENOENT;
	if ((r = get(class_id, inst, &module)))
		return r;
	ours = *module;
	ours.methods = &methods;
	*res = &ours;
	return 0;
}
