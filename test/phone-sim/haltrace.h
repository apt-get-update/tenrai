/* The log lines of halsim.c (the fake HAL) and halrec.c (the recorder on the
 * real one): the same words, so the two can be compared. */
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
		flags & AUDIO_OUTPUT_FLAG_RAW ? "raw" :
		flags & AUDIO_OUTPUT_FLAG_FAST ? "fast" :
		flags & AUDIO_OUTPUT_FLAG_VOIP_RX ? "voip" :
		flags & AUDIO_OUTPUT_FLAG_INCALL_MUSIC ? "uplink" : "other";
}

static const char *mode_name(audio_mode_t m)
{
	return m == AUDIO_MODE_NORMAL ? "normal" : m == AUDIO_MODE_IN_CALL ? "call" :
		m == AUDIO_MODE_IN_COMMUNICATION ? "communication" : "other";
}
