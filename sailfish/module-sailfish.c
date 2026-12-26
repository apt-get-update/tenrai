/* SPDX-License-Identifier: MIT */
/*
 * Tenrai: the Sailfish side of PulseAudio, on WirePlumber.
 *
 * Lipstick (the volume bar and keys) talks to PulseAudio's D-Bus server, not
 * to the session bus: it asks org.pulseaudio.Server for the address of a peer
 * socket, connects there and uses com.Meego.MainVolume2, as Jolla's
 * module-meego-mainvolume serves it. pipewire-pulse has no D-Bus side, so this
 * module serves it.
 *
 * Steps come from Jolla's own tables (/var/lib/nemo-pulseaudio-parameters), the
 * safe step from mainvolume-listening-time-notifier.conf, as in PulseAudio. A
 * step is a gain in dB; it goes onto the default sink through the mixer API,
 * and a volume changed elsewhere (the headphones' own buttons) moves the step.
 * In a call the keys move the call's own steps instead; that level lives in
 * the HAL (droid.voice-volume) and is kept per route, as PulseAudio did.
 *
 * ohmd (the policy daemon, system bus) once decided the audio policy and
 * PulseAudio's module-policy-enforcement carried it out. Now WirePlumber
 * does: its role nodes duck and cork, and Tenrai's policy.lua picks the card
 * profile (the HAL mode) and the routes. This module still registers with
 * ohmd as PulseAudio did and sends it the device states, and it hands
 * policy.lua what only it knows through the "tenrai" metadata: the cellular
 * call and the route the call screen chose (from ohmd), and the jack, read
 * from its input device as droid-extevdev.c did. policy.lua answers with its
 * mode, which picks the volume steps and pauses the players in a call.
 * While audio runs, mce keeps the CPU awake, as module-keepalive asked it.
 * Streams go into ohmd's groups by xpolicy.conf's rules and ohmd's apps. */

#include <wp/wp.h>
#include <signal.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <linux/input.h>

WP_DEFINE_LOCAL_LOG_TOPIC ("m-sailfish")

#define NAME "sailfish"
#define MCE_NAME "com.nokia.mce"
#define MCE_PATH "/com/nokia/mce/request"
#define MCE_IFACE "com.nokia.mce.request"
#define PARAM_DIR "/var/lib/nemo-pulseaudio-parameters"
#define NOTIFIER_CONF "/etc/pulse/mainvolume-listening-time-notifier.conf"
#define XPOLICY "/etc/pulse/xpolicy.conf"
#define MAX_STEPS 64

#define MV_PATH "/com/meego/mainvolume2"
#define MV_IFACE "com.Meego.MainVolume2"
#define CORE_PATH "/org/pulseaudio/core1"
#define SR_PATH "/org/pulseaudio/stream_restore1"
#define SR_IFACE "org.PulseAudio.Ext.StreamRestore1"
#define SR_ENTRY_IFACE SR_IFACE ".RestoreEntry"
#define PA_VOLUME_NORM 65536

#define OHM_NAME "org.freedesktop.ohm"
#define OHM_PATH "/com/nokia/policy"
#define OHM_IFACE "com.nokia.policy"
#define OHM_DECISION OHM_PATH "/decision"

/* What PulseAudio reports to ohmd for the droid card, sinks and sources
 * (driver up), measured on the JP2601. */
static const gchar *const droid_types[] = {
  "ihf", "ihfforcall", "ihfforalien", "ihfandheadset", "ihfandheadphone",
  "ihfandlineout", "ihfandtvout", "earpiece", "earpieceforcall",
  "earpieceforalien", "earpieceandtvout", "headset", "headsetforcall",
  "headsetforalien", "headphone", "headphoneforcall", "headphoneforalien",
  "lineout", "lineoutforcall", "lineoutforalien", "tvout", "usbdevice",
  "usbdeviceforcall", "usbdeviceforalien", "usbheadset", "usbheadsetforcall",
  "usbheadsetforalien", "null", "microphone", "backmicrophone", "voicecall",
  "nullsource", NULL
};
static const gchar *const bt_types[] = {
  "tvoutandbta2dp", "bta2dp", "bta2dpforalien", "bthsp", "bthspforcall",
  "bthspforalien", "bthfp", "bthfpforcall", "bthfpforalien", NULL
};
static const gchar *const a2dp_types[] = { "bta2dp", "bta2dpforalien", NULL };
/* A Bluetooth headset's calls: the HAL does the SCO link (droid card ports). */
static const gchar *const sco_types[] = {
  "bthsp", "bthspforcall", "bthspforalien", "bthfp", "bthfpforcall", "bthfpforalien", NULL
};
/* Jacks: nothing plugged; the voice call port is always there. */
static const gchar *const unplugged[] = {
  "headset", "headphone", "usbdevice", "usbheadset", "usbmicrophone", NULL
};
/* The wired jack: bit 0 headphones (no mic), bit 1 a headset. */
static const gchar *const jack_types[] = { "headphone", "headset" };
/* A USB sound card is ALSA's (the HAL has the built-in card): ohmd's usbdevice, or usbheadset with a mic. */
static const gchar *const usb_types[] = { "usbdevice", "usbheadset" };

static const gchar mv_xml[] =
  "<node><interface name='" MV_IFACE "'>"
  " <property name='InterfaceRevision' type='u' access='read'/>"
  " <property name='StepCount' type='u' access='read'/>"
  " <property name='CurrentStep' type='u' access='readwrite'/>"
  " <property name='HighVolumeStep' type='u' access='read'/>"
  " <property name='CallState' type='s' access='read'/>"
  " <property name='MediaState' type='s' access='read'/>"
  " <signal name='StepsUpdated'><arg type='u'/><arg type='u'/></signal>"
  " <signal name='NotifyListeningTime'><arg type='u'/></signal>"
  " <signal name='NotifyHighVolume'><arg type='u'/></signal>"
  " <signal name='CallStateChanged'><arg type='s'/></signal>"
  " <signal name='MediaStateChanged'><arg type='s'/></signal>"
  "</interface></node>";

/* What ngfd uses of PulseAudio's module-stream-restore. */
static const gchar sr_xml[] =
  "<node><interface name='" SR_IFACE "'>"
  " <method name='AddEntry'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
  "  <arg type='a(uu)' direction='in'/><arg type='b' direction='in'/>"
  "  <arg type='b' direction='in'/><arg type='o' direction='out'/></method>"
  " <method name='GetEntryByName'><arg type='s' direction='in'/>"
  "  <arg type='o' direction='out'/></method>"
  " <property name='InterfaceRevision' type='u' access='read'/>"
  " <property name='Entries' type='ao' access='read'/>"
  " <signal name='NewEntry'><arg type='o'/></signal>"
  " <signal name='EntryRemoved'><arg type='o'/></signal>"
  "</interface><interface name='" SR_ENTRY_IFACE "'>"
  " <property name='Index' type='u' access='read'/>"
  " <property name='Name' type='s' access='read'/>"
  " <property name='Device' type='s' access='read'/>"
  " <property name='Volume' type='a(uu)' access='read'/>"
  " <property name='Mute' type='b' access='read'/>"
  " <signal name='VolumeUpdated'><arg type='a(uu)'/></signal>"
  " <signal name='MuteUpdated'><arg type='b'/></signal>"
  "</interface></node>";

/* What Jolla's module-droid-hidl serves. */
static const gchar ril_xml[] =
  "<node><interface name='org.SailfishOS.AudioSystemPassthrough'>"
  "<method name='set_parameters'><arg type='s' direction='in'/></method>"
  "<method name='get_parameters'><arg type='s' direction='in'/><arg type='s' direction='out'/></method>"
  "</interface></node>";

static const gchar lookup_xml[] =
  "<node><interface name='org.PulseAudio.ServerLookup1'>"
  " <property name='Address' type='s' access='read'/>"
  "</interface></node>";

struct steps {
  guint n;
  gdouble gain[MAX_STEPS];  /* linear amplitude */
  guint high;               /* first high step; 0: no safe step here */
};

/* A stream-restore entry: a level ngfd keeps for one kind of sound. */
struct entry {
  gchar *name;
  guint32 volume;           /* PulseAudio's cubic scale, PA_VOLUME_NORM is 100 % */
  gboolean mute;
  gboolean virtual;         /* the media or call volume: shown, never applied */
};

/* A client on the peer socket and the signals it asked for. */
struct peer {
  GDBusConnection *conn;
  guint filter;             /* peer_filter's id; GDBus frees the peer with it */
  GMutex lock;              /* the filter runs in GDBus' worker thread */
  GPtrArray *signals;       /* "com.Meego.MainVolume2.StepsUpdated", ... */
};

struct _WpSailfishPlugin
{
  WpPlugin parent;
  WpPlugin *mixer;
  WpPlugin *defaults;
  WpObjectManager *nodes;
  GDBusNodeInfo *mv_info, *lookup_info, *sr_info, *ril_info;
  GPtrArray *entries;       /* struct entry, the index is its object path's number */
  GDBusServer *server;
  GDBusConnection *system;
  GCancellable *cancel;
  guint ohm_watch, actions_sub, info_sub;
  gboolean registered;
  gboolean call;            /* ohmd: a call or VoIP is on */
  gboolean voip;            /* ... and it is VoIP: no call steps (yet) */
  gboolean emergency;       /* ohmd: an emergency call, always at full volume */
  gboolean playing;         /* a playback stream runs */
  gboolean bt;              /* a Bluetooth sink is there */
  gint usb;                 /* a USB sound card: 0 none, 1 playback only, 2 with a microphone */
  gint jack_fd;             /* the headset jack's input device, -1: none */
  guint jack_watch;
  guint jacks;              /* bits of jack_types: what is plugged in */
  guint keepalive;          /* mce's heartbeat while audio runs */
  gboolean muted;           /* the call's microphone button */
  gint keepalive_period;    /* s, as mce asks */
  WpImplMetadata *meta;     /* "tenrai": the state for policy.lua, and its mode */
  gchar *policy_mode;       /* policy.lua's mode: call, voip, normal */
  GPtrArray *paused;        /* the players a call paused (struct player) */
  gchar *policy_media;      /* ohmd's media_state */
  gchar *address, *socket_path;
  guint owner_id, owner_id2;
  GList *peers;
  guint32 sink;
  guint32 step_node;        /* where the volume step goes: a role loopback, or a Bluetooth sink */
  gboolean sink_bt;         /* the default sink is a Bluetooth device */
  gchar *route;
  gchar *ohmd_sink;         /* ohmd's last sink device: the call screen's choice */
  struct steps media;
  guint current;
  guint media_step;         /* the media step this route had, to set on a loopback */
  GHashTable *clamped;      /* routes whose saved step was held to the safe one this run */
  struct steps calls;       /* the call's steps on this route */
  guint call_step;
  WpState *state;           /* the call step per route, kept between runs */
  WpProperties *saved;
  gchar **safe_modes;       /* the notifier's mode-list: wired headphones */
  gchar **listen_roles;     /* ... its role-list: music */
  gint64 listen_limit;      /* ... its timeout, µs; 0: no notifier */
  gint64 listen_count;      /* listened so far, µs */
  gint64 listen_since;      /* counting since (monotonic), while listen_timer runs */
  guint listen_timer;
  gboolean listen_told;     /* the first notice of this run went out */
  gchar *media_state;
  GPtrArray *rules, *apps;  /* struct rule: xpolicy.conf, ohmd's stream_info */
  GHashTable *flags;        /* group -> its xpolicy.conf flags */
  GHashTable *limits;       /* group -> ohmd's volume limit, % */
  GHashTable *own;          /* limited stream id -> its own volume */
  GHashTable *outputs, *inputs;  /* stream id -> group */
  GHashTable *vars;         /* xpolicy.conf [variable] */
  GHashTable *ports;        /* [device]: "sink:ihf" -> "$output_speaker" */
  GHashTable *profiles;     /* [card]: "ihf" -> the droid card's profile */
  WpObjectManager *cards;   /* the droid card */
  gchar *mode;              /* the card's output route as a steps' route: ihf, hp, ... */
};

G_DECLARE_FINAL_TYPE (WpSailfishPlugin, wp_sailfish_plugin, WP, SAILFISH_PLUGIN, WpPlugin)
G_DEFINE_TYPE (WpSailfishPlugin, wp_sailfish_plugin, WP_TYPE_PLUGIN)

/* --- steps --- */

/* "x-nemo.mainvolume.media = "0:-20000,1:-3800,..."": mB, -20000 is silence. */
static guint
parse_steps (const gchar *s, gdouble *gain)
{
  guint n = 0;
  int idx, mb, len;

  while (n < MAX_STEPS && sscanf (s, "%d:%d%n", &idx, &mb, &len) == 2) {
    gain[n++] = mb <= -20000 ? 0.0 : pow (10.0, mb / 2000.0);
    s += len;
    if (*s != ',')
      break;
    s++;
  }
  return n;
}

static gchar *
param_value (const gchar *text, const gchar *key)
{
  const gchar *p = strstr (text, key);
  const gchar *q, *e;

  if (!p || !(q = strchr (p, '"')) || !(e = strchr (q + 1, '"')))
    return NULL;
  return g_strndup (q + 1, e - q - 1);
}

static gboolean
voip_mode (WpSailfishPlugin *self)
{
  return self->policy_mode && g_str_equal (self->policy_mode, "voip");
}

/* The media step's key in the saved state: per route, and apart in an app's
 * call, whose steps are the VoIP ones. */
static gchar *
media_key (WpSailfishPlugin *self)
{
  return g_strdup_printf ("%s.%s", voip_mode (self) ? "voip" : "media", self->route);
}

static guint step_of (struct steps *s, gdouble gain);

/* The media step this route was left at; a route never used starts at
 * Jolla's level (x-maemo-route.table: -25 dB, -16 dB for VoIP), not at full.
 * As Jolla's mainvolume, a saved step above the safe one is held to it the
 * first time the route comes in a run. */
static void
load_media_step (WpSailfishPlugin *self)
{
  struct steps *s = &self->media;
  g_autofree gchar *key = media_key (self);
  const gchar *saved = self->saved ? wp_properties_get (self->saved, key) : NULL;
  guint step;

  if (saved)
    step = MIN ((guint) atoi (saved), s->n - 1);
  else
    step = step_of (s, pow (10.0, (voip_mode (self) ? -16.0 : -25.0) / 20.0));
  if (!g_hash_table_contains (self->clamped, key)) {
    if (s->high && step >= s->high) {
      /* Kept, too: the steps load again within a run (a new sink, a call),
       * and the loud one must not come back then. */
      step = s->high - 1;
      wp_properties_setf (self->saved, key, "%u", step);
    }
    g_hash_table_add (self->clamped, g_steal_pointer (&key));
  }
  self->media_step = step;
}

static void
load_steps (WpSailfishPlugin *self)
{
  g_autofree gchar *text = NULL;
  g_autofree gchar *media = NULL;
  g_autofree gchar *high = NULL;
  g_autofree gchar *call = NULL;
  g_autofree gchar *a = g_strdup_printf (PARAM_DIR "/algs/mainvolume/%s", self->route);
  g_autofree gchar *m = g_strdup_printf (PARAM_DIR "/modes/%s/mainvolume", self->route);
  g_autofree gchar *key = g_strdup_printf ("call.%s", self->route);
  struct steps *s = &self->media;
  struct steps *c = &self->calls;
  const gchar *saved;

  s->n = c->n = 0;
  s->high = c->high = 0;
  if (g_file_get_contents (a, &text, NULL, NULL) ||
      g_file_get_contents (m, &text, NULL, NULL)) {
    /* An app's call plays through the graph, on the VoIP steps (as mainvolume). */
    if (self->policy_mode && g_str_equal (self->policy_mode, "voip"))
      media = param_value (text, "x-nemo.mainvolume.voip");
    if (media || (media = param_value (text, "x-nemo.mainvolume.media")))
      s->n = parse_steps (media, s->gain);
    if ((call = param_value (text, "x-nemo.mainvolume.call")))
      c->n = parse_steps (call, c->gain);
  }

  /* As PulseAudio's fallback: linear steps. */
  if (s->n < 2) {
    wp_notice_object (self, "no steps for route %s, using 11 linear steps", self->route);
    s->n = 11;
    for (guint i = 0; i < s->n; i++)
      s->gain[i] = i / 10.0;
  }
  if (c->n < 2) {
    c->n = 6;
    for (guint i = 0; i < c->n; i++)
      c->gain[i] = i / 5.0;
  }

  /* The call's step on this route as it was left; a first call one step
   * below full. */
  saved = self->saved ? wp_properties_get (self->saved, key) : NULL;
  self->call_step = saved ? MIN ((guint) atoi (saved), c->n - 1) : c->n - 2;

  /* The safe step on the routes in the notifier's mode-list, and on
   * Bluetooth too (Jolla leaves it out). */
  if (text && (high = param_value (text, "x-nemo.mainvolume.high-volume-step")) &&
      (g_str_equal (self->route, "bta2dp") || (self->safe_modes &&
       g_strv_contains ((const gchar * const *) self->safe_modes, self->route)))) {
    guint h = atoi (high);
    if (h >= 1 && h < s->n)
      s->high = h;
  }
  load_media_step (self);
  wp_info_object (self, "route %s: %u steps, high volume step %u, media step %u, call step %u of %u",
      self->route, s->n, s->high, self->media_step, self->call_step, c->n);
}

static void
load_safe_modes (WpSailfishPlugin *self)
{
  g_autofree gchar *text = NULL;
  g_auto (GStrv) lines = NULL;

  if (!g_file_get_contents (NOTIFIER_CONF, &text, NULL, NULL))
    return;
  lines = g_strsplit (text, "\n", -1);
  for (gchar **l = lines; *l; l++) {
    gchar *eq = strchr (g_strstrip (*l), '=');
    gboolean modes, roles;

    if (!eq)
      continue;
    modes = g_str_has_prefix (*l, "mode-list");
    roles = g_str_has_prefix (*l, "role-list");
    if (modes || roles) {
      g_auto (GStrv) list = g_strsplit (eq + 1, ",", -1);
      for (gchar **mm = list; *mm; mm++)
        g_strstrip (*mm);
      g_strfreev (modes ? self->safe_modes : self->listen_roles);
      if (modes)
        self->safe_modes = g_steal_pointer (&list);
      else
        self->listen_roles = g_steal_pointer (&list);
    } else if (g_str_has_prefix (*l, "timeout")) {
      self->listen_limit = g_ascii_strtoll (eq + 1, NULL, 10) * 60 * G_USEC_PER_SEC;
    }
  }
}

/* --- volume through the mixer API --- */

static gboolean
mixer_cubic (WpSailfishPlugin *self)
{
  gint scale = 0;
  g_object_get (self->mixer, "scale", &scale, NULL);
  return scale == 1;
}

static gboolean
sink_gain (WpSailfishPlugin *self, gdouble *gain)
{
  g_autoptr (GVariant) v = NULL;
  gdouble vol;
  gboolean mute = FALSE;

  if (!self->step_node)
    return FALSE;
  g_signal_emit_by_name (self->mixer, "get-volume", self->step_node, &v);
  if (!v || !g_variant_lookup (v, "volume", "d", &vol))
    return FALSE;
  g_variant_lookup (v, "mute", "b", &mute);
  if (mixer_cubic (self))
    vol = vol * vol * vol;
  *gain = mute ? 0.0 : vol;
  return TRUE;
}

/* The step nearest to a gain, measured in dB. */
static guint
step_of (struct steps *s, gdouble gain)
{
  gdouble db = 20.0 * log10 (MAX (gain, 1e-5));
  guint best = 0;
  gdouble dist = G_MAXDOUBLE;

  for (guint i = 0; i < s->n; i++) {
    gdouble d = fabs (20.0 * log10 (MAX (s->gain[i], 1e-5)) - db);
    if (d < dist) {
      dist = d;
      best = i;
    }
  }
  return best;
}

static void
set_node_gain (WpSailfishPlugin *self, guint32 id, gdouble gain)
{
  gboolean ok = FALSE;

  if (!id)
    return;
  if (mixer_cubic (self))
    gain = cbrt (gain);
  g_signal_emit_by_name (self->mixer, "set-volume", id,
      g_variant_new_double (gain), &ok);
  if (!ok)
    wp_notice_object (self, "volume not set on node %u", id);
}

static guint32 node_id_by_name (WpSailfishPlugin *self, const gchar *name);

#define FAST_SINK "droid-fast-sink"
#define MEDIA_LOOPBACK "input.loopback.sink.role.multimedia"

static void
set_sink_gain (WpSailfishPlugin *self, gdouble gain)
{
  set_node_gain (self, self->step_node, gain);
  /* The caller may play past the call's loopback: on the low-latency sink
   * (xmatic), or as media (an Android call, Rustrx's classic calls). */
  if (voip_mode (self) && !self->sink_bt) {
    set_node_gain (self, node_id_by_name (self, FAST_SINK), gain);
    set_node_gain (self, node_id_by_name (self, MEDIA_LOOPBACK), gain);
  }
}

/* A node's bound id by its node.name, 0 if it isn't there (yet). */
static guint32
node_id_by_name (WpSailfishPlugin *self, const gchar *name)
{
  g_autoptr (WpNode) node = wp_object_manager_lookup (self->nodes, WP_TYPE_NODE,
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "node.name", "=s", name, NULL);
  return node ? wp_proxy_get_bound_id (WP_PROXY (node)) : 0;
}

#define CALL_LOOPBACK "input.loopback.sink.role.communication"

/* A node at full volume, unless it already is. */
static void
hold_full (WpSailfishPlugin *self, guint32 id)
{
  g_autoptr (GVariant) v = NULL;
  gdouble vol = 1.0;
  gboolean ok = FALSE;

  if (!id)
    return;
  g_signal_emit_by_name (self->mixer, "get-volume", id, &v);
  if (v && g_variant_lookup (v, "volume", "d", &vol) && vol == 1.0)
    return;
  g_signal_emit_by_name (self->mixer, "set-volume", id,
      g_variant_new_double (1.0), &ok);
  wp_info_object (self, "node %u back to full volume (was %.3f)", id, vol);
}

/* The device itself stays at full volume when the step goes to a loopback:
 * WirePlumber restores a saved per-route volume (often 0 %) on every route
 * change, and at 0 % every role (alarm, ringtone, notification) would be
 * silent, not only media, unlike PulseAudio where mainvolume only moves media. */
static void
keep_sink_full (WpSailfishPlugin *self)
{
  if (self->step_node != self->sink)
    hold_full (self, self->sink);
}

/* Media steps move the multimedia loopback, an app's call (policy mode voip,
 * which also switches load_steps to the VoIP steps) the communication
 * loopback, so the call's own device follows the keys. A Bluetooth sink
 * keeps the step on the device, so the headset's own volume stays in step
 * (absolute volume). Returns whether the target changed. */
static gboolean
update_step_node (WpSailfishPlugin *self)
{
  guint32 id = 0;

  if (!self->sink_bt)
    id = node_id_by_name (self, voip_mode (self) ? CALL_LOOPBACK : MEDIA_LOOPBACK);
  if (!id)
    id = self->sink;
  if (id == self->step_node)
    return FALSE;
  wp_info_object (self, "volume step on node %u (default sink %u)", id, self->sink);
  self->step_node = id;
  return TRUE;
}

/* --- the call's volume --- */

/* A cellular call: VoIP plays through the graph and has its own steps. */
static gboolean
call_steps_active (WpSailfishPlugin *self)
{
  return self->call && !self->voip;
}

static struct steps *
active_steps (WpSailfishPlugin *self)
{
  return call_steps_active (self) ? &self->calls : &self->media;
}

static guint
active_step (WpSailfishPlugin *self)
{
  if (!call_steps_active (self))
    return self->current;
  return self->emergency ? self->calls.n - 1 : self->call_step;
}

/* The droid node keeps the level until the call starts: it can go at any
 * time. */
/* A parameter for the droid plugin, on its primary output node. */
static void
send_droid_param (WpSailfishPlugin *self, const gchar *key, const gchar *value)
{
  g_autoptr (WpNode) node = NULL;
  g_autoptr (WpSpaPodBuilder) b = NULL;
  g_autoptr (WpSpaPod) params = NULL;

  if (!self->nodes)
    return;
  node = wp_object_manager_lookup (self->nodes, WP_TYPE_NODE,
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.api", "=s", "droid-hal",
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "media.class", "=s", "Audio/Sink",
      /* the primary output: the VoIP and call nodes have no card device */
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "card.profile.device", "=s", "0", NULL);
  if (!node)
    return;
  b = wp_spa_pod_builder_new_struct ();
  wp_spa_pod_builder_add_string (b, key);
  wp_spa_pod_builder_add_string (b, value);
  params = wp_spa_pod_builder_end (b);
  wp_pipewire_object_set_param (WP_PIPEWIRE_OBJECT (node), "Props", 0,
      wp_spa_pod_new_object ("Spa:Pod:Object:Param:Props", "Props",
          "params", "P", params, NULL));
}

static void
send_call_volume (WpSailfishPlugin *self)
{
  gchar v[G_ASCII_DTOSTR_BUF_SIZE];
  guint step = self->emergency ? self->calls.n - 1 : self->call_step;

  if (!self->calls.n)
    return;
  g_ascii_formatd (v, sizeof v, "%.3f", self->calls.gain[step]);
  send_droid_param (self, "droid.voice-volume", v);
  wp_info_object (self, "call volume: step %u, %s", step, v);
}

static void
set_call_step (WpSailfishPlugin *self, guint step)
{
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));
  g_autofree gchar *key = g_strdup_printf ("call.%s", self->route);

  self->call_step = step;
  wp_properties_setf (self->saved, key, "%u", step);
  wp_state_save_after_timeout (self->state, core, self->saved);
  send_call_volume (self);
}

/* The user's media step on a loopback, kept for this route. Only a step set
 * over MainVolume2 is saved: a restore must not count as the user's choice. */
static void
set_media_step (WpSailfishPlugin *self, guint step)
{
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));
  g_autofree gchar *key = media_key (self);

  self->media_step = step;
  wp_properties_setf (self->saved, key, "%u", step);
  wp_state_save_after_timeout (self->state, core, self->saved);
}

/* --- signals to the peers that listen --- */

static void
emit_on (WpSailfishPlugin *self, const gchar *path, const gchar *iface,
    const gchar *member, GVariant *args)
{
  g_autofree gchar *full = g_strconcat (iface, ".", member, NULL);

  g_variant_ref_sink (args);
  for (GList *l = self->peers; l; l = l->next) {
    struct peer *p = l->data;
    gboolean wants = FALSE;

    g_mutex_lock (&p->lock);
    for (guint i = 0; i < p->signals->len && !wants; i++)
      wants = g_str_equal (g_ptr_array_index (p->signals, i), full);
    g_mutex_unlock (&p->lock);
    if (wants)
      g_dbus_connection_emit_signal (p->conn, NULL, path, iface, member, args, NULL);
  }
  g_variant_unref (args);
}

static void
emit (WpSailfishPlugin *self, const gchar *member, GVariant *args)
{
  emit_on (self, MV_PATH, MV_IFACE, member, args);
}

static void update_virtual_entries (WpSailfishPlugin *self);
static void check_listening (WpSailfishPlugin *self);

static void
emit_steps (WpSailfishPlugin *self)
{
  update_virtual_entries (self);
  emit (self, "StepsUpdated", g_variant_new ("(uu)", active_steps (self)->n, active_step (self)));
}

static void
emit_high_volume (WpSailfishPlugin *self)
{
  /* The safe step is the one below the first high one; 0 means none. */
  emit (self, "NotifyHighVolume",
      g_variant_new ("(u)", self->media.high ? self->media.high - 1 : 0));
}

static void
update_step (WpSailfishPlugin *self)
{
  gdouble gain;
  guint step;

  if (!sink_gain (self, &gain))
    return;
  step = step_of (&self->media, gain);
  if (step != self->current) {
    wp_debug_object (self, "volume %.4f is step %u", gain, step);
    self->current = step;
    emit_steps (self);
  }
}

static void
update_sink (WpSailfishPlugin *self)
{
  guint32 id = 0;
  g_autoptr (WpNode) node = NULL;
  const gchar *api = NULL;
  const gchar *route;

  g_signal_emit_by_name (self->defaults, "get-default-node", "Audio/Sink", &id);
  if (id == G_MAXUINT32)
    id = 0;
  if (id)
    node = wp_object_manager_lookup (self->nodes, WP_TYPE_NODE,
        WP_CONSTRAINT_TYPE_G_PROPERTY, "bound-id", "=u", id, NULL);
  if (node)
    api = wp_pipewire_object_get_property (WP_PIPEWIRE_OBJECT (node), "device.api");

  /* Bluetooth, USB, or the card's own output route; until it is known, the speaker. */
  route = (api && g_str_equal (api, "bluez5")) ? "bta2dp" :
      (api && g_str_equal (api, "alsa")) ? "usbaudio" : self->mode ? self->mode : "ihf";

  self->sink_bt = api && g_str_equal (api, "bluez5");
  if (id != self->sink) {
    self->sink = id;
    self->step_node = 0;
  }
  if (!update_step_node (self) && self->route && g_str_equal (route, self->route)) {
    keep_sink_full (self);
    return;
  }
  g_free (self->route);
  self->route = g_strdup (route);
  load_steps (self);
  send_call_volume (self);
  check_listening (self);
  if (self->step_node != self->sink) {
    /* A loopback: this route's own step on it first, then the device to full. */
    self->current = self->media_step;
    set_sink_gain (self, self->media.gain[self->current]);
    keep_sink_full (self);
  } else {
    /* The device takes the step (Bluetooth: absolute volume); the loopbacks
     * on its path pass media through at full. */
    if (self->sink_bt) {
      hold_full (self, node_id_by_name (self, MEDIA_LOOPBACK));
      hold_full (self, node_id_by_name (self, CALL_LOOPBACK));
    }
    self->current = G_MAXUINT;
    update_step (self);
    if (self->current == G_MAXUINT)
      self->current = 0;
  }
  emit_steps (self);
  emit_high_volume (self);
}

static void
on_mixer_changed (WpPlugin *mixer, guint32 id, WpSailfishPlugin *self)
{
  if (id == self->step_node)
    update_step (self);
  else if (id == self->sink)
    keep_sink_full (self);
}

static void
on_defaults_changed (WpPlugin *defaults, WpSailfishPlugin *self)
{
  update_sink (self);
}

/* --- com.Meego.MainVolume2 --- */

static GVariant *
mv_get_property (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *prop, GError **error, gpointer data)
{
  WpSailfishPlugin *self = data;

  if (g_str_equal (prop, "InterfaceRevision"))
    return g_variant_new_uint32 (3);
  if (g_str_equal (prop, "StepCount"))
    return g_variant_new_uint32 (active_steps (self)->n);
  if (g_str_equal (prop, "CurrentStep"))
    return g_variant_new_uint32 (active_step (self));
  if (g_str_equal (prop, "HighVolumeStep"))
    return g_variant_new_uint32 (active_steps (self)->high);
  if (g_str_equal (prop, "MediaState"))
    return g_variant_new_string (self->media_state);
  if (g_str_equal (prop, "CallState"))
    return g_variant_new_string (self->call ? "active" : "inactive");
  g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "%s", prop);
  return NULL;
}

static gboolean
mv_set_property (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *prop, GVariant *value, GError **error,
    gpointer data)
{
  WpSailfishPlugin *self = data;
  guint step;

  if (!g_str_equal (prop, "CurrentStep")) {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_PROPERTY_READ_ONLY, "%s", prop);
    return FALSE;
  }
  step = g_variant_get_uint32 (value);
  if (step >= active_steps (self)->n) {
    g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
        "Step %u out of bounds.", step);
    return FALSE;
  }
  wp_debug_object (self, "set step %u", step);
  if (!call_steps_active (self)) {
    self->current = step;
    set_sink_gain (self, self->media.gain[step]);
    if (self->step_node != self->sink)
      set_media_step (self, step);
  } else if (!self->emergency) {
    set_call_step (self, step);
  }
  emit_steps (self);
  return TRUE;
}

static const GDBusInterfaceVTable mv_vtable = {
  NULL, mv_get_property, mv_set_property, { 0 }
};

static GVariant *
lookup_get_property (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *prop, GError **error, gpointer data)
{
  WpSailfishPlugin *self = data;
  return g_variant_new_string (self->address);
}

static const GDBusInterfaceVTable lookup_vtable = {
  NULL, lookup_get_property, NULL, { 0 }
};

/* --- org.PulseAudio.Ext.StreamRestore1 ---
 *
 * ngfd keeps its levels here: the ringtone, system sounds, key tones, alarms,
 * a notification while music plays. Each of its sounds names one entry
 * (module-stream-restore.id) or has a role ("sink-input-by-media-role:R"),
 * and PulseAudio set the stream to that entry's volume; this does the same
 * through the mixer API. Two entries mirror mainvolume, as in PulseAudio:
 * ngfd derives levels from them (the notification while music plays). */

#define ROLE_PREFIX "sink-input-by-media-role:"
#define MEDIA_ENTRY ROLE_PREFIX "x-maemo"
#define CALL_ENTRY ROLE_PREFIX "phone"

static void
entry_free (struct entry *e)
{
  g_free (e->name);
  g_free (e);
}

static guint
entry_index (WpSailfishPlugin *self, const gchar *name)
{
  for (guint i = 0; self->entries && i < self->entries->len; i++)
    if (g_str_equal (((struct entry *) g_ptr_array_index (self->entries, i))->name, name))
      return i;
  return G_MAXUINT;
}

static struct entry *
entry_of_path (WpSailfishPlugin *self, const gchar *path)
{
  guint i;

  if (!path || sscanf (path, SR_PATH "/entry%u", &i) != 1 || i >= self->entries->len)
    return NULL;
  return g_ptr_array_index (self->entries, i);
}

static GVariant *
entry_volume (struct entry *e)
{
  return g_variant_new_parsed ("[(%u, %u)]", (guint32) 0, e->volume);
}

/* The stream's entry, if ngfd keeps one for it. */
static struct entry *
entry_of_node (WpSailfishPlugin *self, WpPipewireObject *node)
{
  const gchar *cls = wp_pipewire_object_get_property (node, "media.class");
  const gchar *id = wp_pipewire_object_get_property (node, "module-stream-restore.id");
  const gchar *role = wp_pipewire_object_get_property (node, "media.role");
  g_autofree gchar *by_role = NULL;
  guint i;

  if (g_strcmp0 (cls, "Stream/Output/Audio"))
    return NULL;
  if (!id && role)
    id = by_role = g_strconcat (ROLE_PREFIX, role, NULL);
  if (!id || (i = entry_index (self, id)) == G_MAXUINT)
    return NULL;
  struct entry *e = g_ptr_array_index (self->entries, i);
  return e->virtual ? NULL : e;
}

/* The stream's channel count, from its channelVolumes. */
static guint
stream_channels (WpPipewireObject *node)
{
  g_autoptr (WpIterator) it = wp_pipewire_object_enum_params_sync (node, "Props", NULL);
  GValue v = G_VALUE_INIT;
  guint n = 0;

  for (; it && wp_iterator_next (it, &v); g_value_unset (&v)) {
    g_autoptr (WpSpaPod) cv = NULL;
    if (wp_spa_pod_get_object (g_value_get_boxed (&v), NULL,
            "channelVolumes", "P", &cv, NULL) && wp_spa_pod_is_array (cv)) {
      g_autoptr (WpIterator) ai = wp_spa_pod_new_iterator (cv);
      GValue av = G_VALUE_INIT;
      for (n = 0; wp_iterator_next (ai, &av); g_value_unset (&av))
        n++;
    }
  }
  return n ? n : 2;
}

/* Straight onto the stream, as a pulse client's own volume: the mixer API
 * does not know a stream yet when it appears here. */
static void
apply_entry_to (WpSailfishPlugin *self, WpPipewireObject *node, struct entry *e)
{
  gfloat v = (gfloat) e->volume / PA_VOLUME_NORM;
  guint n = stream_channels (node);
  g_autoptr (WpSpaPodBuilder) b = wp_spa_pod_builder_new_array ();
  g_autoptr (WpSpaPod) cv = NULL;

  for (guint i = 0; i < n; i++)
    wp_spa_pod_builder_add_float (b, v * v * v);
  cv = wp_spa_pod_builder_end (b);
  wp_pipewire_object_set_param (node, "Props", 0,
      wp_spa_pod_new_object ("Spa:Pod:Object:Param:Props", "Props",
          "channelVolumes", "P", cv, "mute", "b", e->mute, NULL));
  wp_debug_object (self, "stream %u: %s %u%%%s", wp_proxy_get_bound_id (WP_PROXY (node)),
      e->name, e->volume * 100 / PA_VOLUME_NORM, e->mute ? " muted" : "");
}

static void
apply_entry (WpSailfishPlugin *self, struct entry *e)
{
  g_autoptr (WpIterator) it = NULL;
  GValue v = G_VALUE_INIT;

  if (!self->nodes || e->virtual)
    return;
  it = wp_object_manager_new_filtered_iterator (self->nodes, WP_TYPE_NODE,
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "media.class", "=s", "Stream/Output/Audio", NULL);
  for (; wp_iterator_next (it, &v); g_value_unset (&v)) {
    WpPipewireObject *node = g_value_get_object (&v);
    if (entry_of_node (self, node) == e)
      apply_entry_to (self, node, e);
  }
}

/* Set an entry, creating it if new; signals what changed. */
static guint
set_entry (WpSailfishPlugin *self, const gchar *name, guint32 volume,
    gboolean mute, gboolean virtual)
{
  guint i = entry_index (self, name);
  struct entry *e;
  g_autofree gchar *path = NULL;

  if (i == G_MAXUINT) {
    e = g_new0 (struct entry, 1);
    e->name = g_strdup (name);
    e->volume = G_MAXUINT32;
    i = self->entries->len;
    g_ptr_array_add (self->entries, e);
    path = g_strdup_printf (SR_PATH "/entry%u", i);
    emit_on (self, SR_PATH, SR_IFACE, "NewEntry", g_variant_new ("(o)", path));
  }
  e = g_ptr_array_index (self->entries, i);
  e->virtual = virtual;
  if (!path)
    path = g_strdup_printf (SR_PATH "/entry%u", i);
  if (e->volume != volume) {
    e->volume = volume;
    emit_on (self, path, SR_ENTRY_IFACE, "VolumeUpdated",
        g_variant_new_tuple ((GVariant *[]) { entry_volume (e) }, 1));
  }
  if (e->mute != mute) {
    e->mute = mute;
    emit_on (self, path, SR_ENTRY_IFACE, "MuteUpdated", g_variant_new ("(b)", mute));
  }
  return i;
}

static void
update_virtual_entries (WpSailfishPlugin *self)
{
  if (!self->entries)
    return;
  if (self->media.n && self->current < self->media.n)
    set_entry (self, MEDIA_ENTRY,
        cbrt (self->media.gain[self->current]) * PA_VOLUME_NORM, FALSE, TRUE);
  if (self->calls.n)
    set_entry (self, CALL_ENTRY, cbrt (self->calls.gain[self->emergency ?
        self->calls.n - 1 : self->call_step]) * PA_VOLUME_NORM, FALSE, TRUE);
}

/* ngfd sets its levels once, at start and on a profile change: they are kept
 * for a WirePlumber that restarts under it. */
static void
save_entry (WpSailfishPlugin *self, struct entry *e)
{
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));
  g_autofree gchar *key = g_strconcat ("restore.", e->name, NULL);

  wp_properties_setf (self->saved, key, "%u %d", e->volume, e->mute);
  wp_state_save_after_timeout (self->state, core, self->saved);
}

static void
load_entries (WpSailfishPlugin *self)
{
  g_autoptr (WpIterator) it = wp_properties_new_iterator (self->saved);
  GValue v = G_VALUE_INIT;

  for (; wp_iterator_next (it, &v); g_value_unset (&v)) {
    WpPropertiesItem *pi = g_value_get_boxed (&v);
    const gchar *key = wp_properties_item_get_key (pi);
    guint vol;
    gint mute;

    if (g_str_has_prefix (key, "restore.") &&
        sscanf (wp_properties_item_get_value (pi), "%u %d", &vol, &mute) == 2)
      set_entry (self, key + strlen ("restore."), vol, mute, FALSE);
  }
}

static void
sr_method_call (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *method, GVariant *params,
    GDBusMethodInvocation *inv, gpointer data)
{
  WpSailfishPlugin *self = data;
  const gchar *name;
  guint i;

  if (g_str_equal (method, "AddEntry")) {
    g_autoptr (GVariantIter) vols = NULL;
    const gchar *device;
    gboolean mute, apply;
    guint32 ch, vol, sum = 0, n = 0;

    g_variant_get (params, "(&s&sa(uu)bb)", &name, &device, &vols, &mute, &apply);
    while (g_variant_iter_next (vols, "(uu)", &ch, &vol)) {
      sum += vol;
      n++;
    }
    i = entry_index (self, name);
    if (i != G_MAXUINT && ((struct entry *) g_ptr_array_index (self->entries, i))->virtual) {
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.PulseAudio.Core1.InvalidArgumentError", "This entry belongs to mainvolume.");
      return;
    }
    i = set_entry (self, name, n ? sum / n : 0, mute, FALSE);
    struct entry *e = g_ptr_array_index (self->entries, i);
    wp_info_object (self, "level %s: %u%%%s", name, e->volume * 100 / PA_VOLUME_NORM,
        mute ? " muted" : "");
    save_entry (self, e);
    if (apply)
      apply_entry (self, e);
  } else if (g_str_equal (method, "GetEntryByName")) {
    g_variant_get (params, "(&s)", &name);
    if ((i = entry_index (self, name)) == G_MAXUINT) {
      g_dbus_method_invocation_return_dbus_error (inv,
          "org.PulseAudio.Core1.NoSuchEntityError", "No such entry.");
      return;
    }
  } else {
    g_dbus_method_invocation_return_error (inv, G_DBUS_ERROR,
        G_DBUS_ERROR_UNKNOWN_METHOD, "%s", method);
    return;
  }
  {
    g_autofree gchar *p = g_strdup_printf (SR_PATH "/entry%u", i);
    g_dbus_method_invocation_return_value (inv, g_variant_new ("(o)", p));
  }
}

static GVariant *
sr_get_property (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *prop, GError **error, gpointer data)
{
  WpSailfishPlugin *self = data;
  struct entry *e = entry_of_path (self, path);

  if (g_str_equal (prop, "InterfaceRevision"))
    return g_variant_new_uint32 (0);
  if (g_str_equal (prop, "Entries")) {
    GVariantBuilder b;
    g_variant_builder_init (&b, G_VARIANT_TYPE ("ao"));
    for (guint i = 0; i < self->entries->len; i++) {
      g_autofree gchar *p = g_strdup_printf (SR_PATH "/entry%u", i);
      g_variant_builder_add (&b, "o", p);
    }
    return g_variant_builder_end (&b);
  }
  if (e && g_str_equal (prop, "Index"))
    return g_variant_new_uint32 (entry_index (self, e->name));
  if (e && g_str_equal (prop, "Name"))
    return g_variant_new_string (e->name);
  if (e && g_str_equal (prop, "Device"))
    return g_variant_new_string ("");
  if (e && g_str_equal (prop, "Volume"))
    return entry_volume (e);
  if (e && g_str_equal (prop, "Mute"))
    return g_variant_new_boolean (e->mute);
  g_set_error (error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "%s", prop);
  return NULL;
}

static const GDBusInterfaceVTable sr_vtable = {
  sr_method_call, sr_get_property, NULL, { 0 }
};

/* One subtree: the root (node NULL) and its entries. */
static gchar **
sr_enumerate (GDBusConnection *c, const gchar *sender, const gchar *path, gpointer data)
{
  WpSailfishPlugin *self = data;
  GPtrArray *a = g_ptr_array_new ();

  for (guint i = 0; i < self->entries->len; i++)
    g_ptr_array_add (a, g_strdup_printf ("entry%u", i));
  g_ptr_array_add (a, NULL);
  return (gchar **) g_ptr_array_free (a, FALSE);
}

static GDBusInterfaceInfo **
sr_introspect (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *node, gpointer data)
{
  WpSailfishPlugin *self = data;
  g_autofree gchar *full = node ? g_strdup_printf (SR_PATH "/%s", node) : NULL;
  GDBusInterfaceInfo **infos;

  if (node && !entry_of_path (self, full))
    return NULL;
  infos = g_new0 (GDBusInterfaceInfo *, 2);
  infos[0] = g_dbus_interface_info_ref (self->sr_info->interfaces[node ? 1 : 0]);
  return infos;
}

static const GDBusInterfaceVTable *
sr_dispatch (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *node, gpointer *out_data, gpointer data)
{
  *out_data = data;
  return &sr_vtable;
}

static const GDBusSubtreeVTable sr_subtree = {
  sr_enumerate, sr_introspect, sr_dispatch, { 0 }
};

/* --- the modem's word to the HAL ---
 *
 * On a Qualcomm phone the HAL starts a call only once the modem's side says so
 * ("vsid=297816064;call_state=2"). It says it to Jolla's helper, which PulseAudio's
 * module-droid-hidl runs and tenrai-ril.service runs here; the helper hands it on over
 * the peer socket, and this sends it to the droid plugin. */

#define RIL_PATH "/org/sailfishos/audiosystempassthrough"

static void
ril_method_call (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *method, GVariant *args,
    GDBusMethodInvocation *inv, gpointer data)
{
  WpSailfishPlugin *self = data;
  const gchar *kv = NULL;

  if (g_str_equal (method, "get_parameters")) {
    /* The HAL runs in another process; no one is known to ask. */
    g_dbus_method_invocation_return_value (inv, g_variant_new ("(s)", ""));
    return;
  }
  g_variant_get (args, "(&s)", &kv);
  wp_info_object (self, "from the modem: %s", kv);
  send_droid_param (self, "droid.hal-parameters", kv);
  g_dbus_method_invocation_return_value (inv, NULL);
}

static const GDBusInterfaceVTable ril_vtable = { ril_method_call, NULL, NULL, { 0 } };

/* --- the peer socket --- */

/* ListenForSignal comes without an interface, which GDBus' object dispatch
 * does not route; a filter takes it before that. Runs in the worker thread. */
static GDBusMessage *
peer_filter (GDBusConnection *conn, GDBusMessage *msg, gboolean incoming, gpointer data)
{
  struct peer *p = data;
  const gchar *member = g_dbus_message_get_member (msg);
  const gchar *path = g_dbus_message_get_path (msg);
  gboolean listen, stop;
  const gchar *sig = NULL;

  if (!incoming || g_dbus_message_get_message_type (msg) != G_DBUS_MESSAGE_TYPE_METHOD_CALL ||
      g_strcmp0 (path, CORE_PATH) != 0)
    return msg;

  listen = g_strcmp0 (member, "ListenForSignal") == 0;
  stop = g_strcmp0 (member, "StopListeningForSignal") == 0;
  if (!listen && !stop)
    return msg;

  if (g_dbus_message_get_body (msg))
    g_variant_get_child (g_dbus_message_get_body (msg), 0, "&s", &sig);

  if (sig) {
    g_mutex_lock (&p->lock);
    for (guint i = 0; i < p->signals->len; i++)
      if (g_str_equal (g_ptr_array_index (p->signals, i), sig)) {
        g_ptr_array_remove_index (p->signals, i);
        break;
      }
    if (listen)
      g_ptr_array_add (p->signals, g_strdup (sig));
    g_mutex_unlock (&p->lock);
  }

  if (!(g_dbus_message_get_flags (msg) & G_DBUS_MESSAGE_FLAGS_NO_REPLY_EXPECTED)) {
    g_autoptr (GDBusMessage) reply = g_dbus_message_new_method_reply (msg);
    g_dbus_connection_send_message (conn, reply, G_DBUS_SEND_MESSAGE_FLAGS_NONE, NULL, NULL);
  }
  g_object_unref (msg);
  return NULL;
}

/* GDBus calls this when the filter is gone and no thread runs it any more. */
static void
peer_destroy (gpointer data)
{
  struct peer *p = data;

  g_ptr_array_unref (p->signals);
  g_mutex_clear (&p->lock);
  g_free (p);
}

static void
peer_free (struct peer *p)
{
  GDBusConnection *conn = p->conn;

  /* May free p at once (peer_destroy). */
  g_dbus_connection_remove_filter (conn, p->filter);
  g_object_unref (conn);
}

static void
on_peer_closed (GDBusConnection *conn, gboolean remote, GError *error, WpSailfishPlugin *self)
{
  for (GList *l = self->peers; l; l = l->next) {
    struct peer *p = l->data;
    if (p->conn == conn) {
      self->peers = g_list_delete_link (self->peers, l);
      peer_free (p);
      wp_debug_object (self, "peer gone");
      return;
    }
  }
}

static gboolean
on_new_connection (GDBusServer *server, GDBusConnection *conn, WpSailfishPlugin *self)
{
  struct peer *p = g_new0 (struct peer, 1);
  g_autoptr (GError) error = NULL;

  p->conn = g_object_ref (conn);
  p->signals = g_ptr_array_new_with_free_func (g_free);
  g_mutex_init (&p->lock);
  p->filter = g_dbus_connection_add_filter (conn, peer_filter, p, peer_destroy);
  if (!g_dbus_connection_register_object (conn, MV_PATH, self->mv_info->interfaces[0],
          &mv_vtable, self, NULL, &error)) {
    wp_warning_object (self, "MainVolume2 not registered: %s", error->message);
    peer_free (p);
    return FALSE;
  }
  if (!g_dbus_connection_register_subtree (conn, SR_PATH, &sr_subtree,
          G_DBUS_SUBTREE_FLAGS_DISPATCH_TO_UNENUMERATED_NODES, self, NULL, &error))
    wp_warning_object (self, "StreamRestore1 not registered: %s", error->message);
  g_clear_error (&error);
  if (!g_dbus_connection_register_object (conn, RIL_PATH, self->ril_info->interfaces[0],
          &ril_vtable, self, NULL, &error))
    wp_warning_object (self, "AudioSystemPassthrough not registered: %s", error->message);
  g_signal_connect_object (conn, "closed", G_CALLBACK (on_peer_closed), self, 0);
  self->peers = g_list_prepend (self->peers, p);
  wp_debug_object (self, "new peer");
  return TRUE;
}

/* Same user only, as PulseAudio's socket in the user's runtime dir. */
static gboolean
on_authorize (GDBusAuthObserver *obs, GIOStream *stream, GCredentials *cred, gpointer data)
{
  return cred && g_credentials_get_unix_user (cred, NULL) == getuid ();
}

static gboolean
start_server (WpSailfishPlugin *self, GError **error)
{
  const gchar *rt = g_get_user_runtime_dir ();
  g_autofree gchar *dir = g_build_filename (rt, "pulse", NULL);
  g_autofree gchar *guid = g_dbus_generate_guid ();
  g_autoptr (GDBusAuthObserver) obs = g_dbus_auth_observer_new ();

  g_mkdir_with_parents (dir, 0700);
  self->socket_path = g_build_filename (dir, "dbus-socket", NULL);
  g_unlink (self->socket_path);
  self->address = g_strdup_printf ("unix:path=%s", self->socket_path);

  g_signal_connect (obs, "authorize-authenticated-peer", G_CALLBACK (on_authorize), NULL);
  self->server = g_dbus_server_new_sync (self->address, G_DBUS_SERVER_FLAGS_NONE,
      guid, obs, NULL, error);
  if (!self->server)
    return FALSE;
  g_signal_connect_object (self->server, "new-connection",
      G_CALLBACK (on_new_connection), self, 0);
  g_dbus_server_start (self->server);
  wp_info_object (self, "MainVolume2 at %s", self->address);
  return TRUE;
}

/* org.pulseaudio.Server on the session bus: lipstick watches for it and asks
 * it where the peer socket is. */
static void
on_bus_acquired (GDBusConnection *conn, const gchar *name, gpointer data)
{
  WpSailfishPlugin *self = data;
  g_autoptr (GError) error = NULL;

  if (!g_dbus_connection_register_object (conn, "/org/pulseaudio/server_lookup1",
          self->lookup_info->interfaces[0], &lookup_vtable, self, NULL, &error))
    wp_warning_object (self, "server lookup not registered: %s", error->message);
}

static void
on_name_lost (GDBusConnection *conn, const gchar *name, gpointer data)
{
  wp_warning_object (data, "%s is taken (PulseAudio still running?)", name);
}

/* As module-meego-mainvolume: no media state in a call; else ohmd's, and
 * "background" while a stream plays. Lipstick sends the volume keys to the
 * ringtone when it is "inactive". */
static void
refresh_media (WpSailfishPlugin *self)
{
  const gchar *state = "inactive";

  if (!self->call) {
    if (self->playing)
      state = "background";
    if (self->policy_media && !g_str_equal (self->policy_media, "inactive"))
      state = self->policy_media;
  }
  if (!g_strcmp0 (state, self->media_state))
    return;
  g_free (self->media_state);
  self->media_state = g_strdup (state);
  wp_debug_object (self, "media %s", state);
  emit (self, "MediaStateChanged", g_variant_new ("(s)", state));
}

static gboolean
any_node (WpSailfishPlugin *self, const gchar *class, const gchar *api, gboolean running)
{
  g_autoptr (WpIterator) it = wp_object_manager_new_filtered_iterator (self->nodes,
      WP_TYPE_NODE, WP_CONSTRAINT_TYPE_PW_PROPERTY, "media.class", "=s", class, NULL);
  GValue v = G_VALUE_INIT;
  gboolean found = FALSE;

  while (!found && wp_iterator_next (it, &v)) {
    WpNode *node = g_value_get_object (&v);
    const gchar *a = wp_pipewire_object_get_property (WP_PIPEWIRE_OBJECT (node), "device.api");

    found = (!api || !g_strcmp0 (a, api)) &&
        (!running || wp_node_get_state (node, NULL) == WP_NODE_STATE_RUNNING);
    g_value_unset (&v);
  }
  return found;
}

/* --- the long listening notice (EN 50332-3), as mainvolume's watchdog ---
 *
 * Music on wired headphones counts towards the notifier's timeout (20 h);
 * when it is reached lipstick warns again. The count survives restarts. */

/* Music: a role in the role-list, or none (PulseAudio's module-match gave
 * every stream without one "x-maemo"); not an ngfd sound. */
static gboolean
music_playing (WpSailfishPlugin *self)
{
  g_autoptr (WpIterator) it = wp_object_manager_new_filtered_iterator (self->nodes,
      WP_TYPE_NODE, WP_CONSTRAINT_TYPE_PW_PROPERTY, "media.class", "=s",
      "Stream/Output/Audio", NULL);
  GValue v = G_VALUE_INIT;
  gboolean found = FALSE;

  for (; !found && wp_iterator_next (it, &v); g_value_unset (&v)) {
    WpPipewireObject *node = g_value_get_object (&v);
    const gchar *role = wp_pipewire_object_get_property (node, "media.role");

    found = wp_node_get_state (WP_NODE (node), NULL) == WP_NODE_STATE_RUNNING &&
        !wp_pipewire_object_get_property (node, "module-stream-restore.id") &&
        (!role || (self->listen_roles &&
            g_strv_contains ((const gchar * const *) self->listen_roles, role)));
  }
  return found;
}

static void
save_listening (WpSailfishPlugin *self)
{
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));

  wp_properties_setf (self->saved, "listening", "%" G_GINT64_FORMAT,
      self->listen_count / G_USEC_PER_SEC);
  wp_state_save_after_timeout (self->state, core, self->saved);
}

static void
pause_listening (WpSailfishPlugin *self)
{
  if (!self->listen_timer)
    return;
  g_source_remove (self->listen_timer);
  self->listen_timer = 0;
  self->listen_count += g_get_monotonic_time () - self->listen_since;
  wp_debug_object (self, "listening paused at %" G_GINT64_FORMAT " min",
      self->listen_count / G_USEC_PER_SEC / 60);
  save_listening (self);
}

static gboolean
on_listening_done (gpointer data)
{
  WpSailfishPlugin *self = data;

  self->listen_timer = 0;
  self->listen_count = 0;
  save_listening (self);
  wp_info_object (self, "listened %" G_GINT64_FORMAT " min: notice",
      self->listen_limit / G_USEC_PER_SEC / 60);
  emit (self, "NotifyListeningTime",
      g_variant_new ("(u)", (guint32) (self->listen_limit / G_USEC_PER_SEC / 60)));
  check_listening (self);
  return G_SOURCE_REMOVE;
}

static void
check_listening (WpSailfishPlugin *self)
{
  gboolean counts = self->listen_limit && !self->call && self->route &&
      self->safe_modes && g_strv_contains ((const gchar * const *) self->safe_modes,
          self->route) && music_playing (self);
  gint64 left;

  if (!counts) {
    pause_listening (self);
    return;
  }
  if (self->listen_timer)
    return;
  if (!self->listen_told) {
    /* As PulseAudio: the first start of a run says so, with 0. */
    self->listen_told = TRUE;
    emit (self, "NotifyListeningTime", g_variant_new ("(u)", 0));
  }
  self->listen_since = g_get_monotonic_time ();
  left = MAX (self->listen_limit - self->listen_count, 0);
  self->listen_timer = g_timeout_add_seconds ((guint) (left / G_USEC_PER_SEC) + 1,
      on_listening_done, self);
  wp_debug_object (self, "listening counts, %" G_GINT64_FORMAT " min left",
      left / G_USEC_PER_SEC / 60);
}

/* --- keepalive: the CPU stays awake while audio runs, as module-keepalive --- */

static void
mce_call (WpSailfishPlugin *self, const gchar *method)
{
  if (self->system)
    g_dbus_connection_call (self->system, MCE_NAME, MCE_PATH, MCE_IFACE, method,
        g_variant_new ("(s)", NAME), NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static gboolean
on_keepalive (gpointer data)
{
  mce_call (data, "req_cpu_keepalive_start");
  return G_SOURCE_CONTINUE;
}

static void
on_keepalive_period (GObject *bus, GAsyncResult *res, gpointer data)
{
  g_autoptr (GVariant) r = g_dbus_connection_call_finish (G_DBUS_CONNECTION (bus), res, NULL);

  if (r)
    g_variant_get (r, "(i)", &((WpSailfishPlugin *) data)->keepalive_period);
}

static void
update_keepalive (WpSailfishPlugin *self)
{
  gboolean want = self->playing || any_node (self, "Stream/Input/Audio", NULL, TRUE);

  if (want == (self->keepalive != 0))
    return;
  if (want) {
    mce_call (self, "req_cpu_keepalive_start");
    self->keepalive = g_timeout_add_seconds (MAX (self->keepalive_period, 1),
        on_keepalive, self);
  } else {
    g_clear_handle_id (&self->keepalive, g_source_remove);
    mce_call (self, "req_cpu_keepalive_stop");
  }
  wp_debug_object (self, "keepalive %s", want ? "on" : "off");
}

static void
update_media (WpSailfishPlugin *self)
{
  self->playing = any_node (self, "Stream/Output/Audio", NULL, TRUE);
  refresh_media (self);
  check_listening (self);
  update_keepalive (self);
}

/* --- groups: which policy group a stream is in, as module-policy-enforcement --- */

/* An xpolicy.conf [stream] rule, or an app ohmd registered (stream_info). */
struct rule {
  gchar *app_id, *exe, *sink, *prop, *method, *arg, *group;
};

static void
rule_free (struct rule *r)
{
  g_free (r->app_id); g_free (r->exe); g_free (r->sink);
  g_free (r->prop); g_free (r->method); g_free (r->arg); g_free (r->group);
  g_free (r);
}

/* As policy-enforcement: blanks out, quotes off, a comment ends the line. */
static gchar *
xpolicy_line (const gchar *in)
{
  GString *out = g_string_new (NULL);
  gboolean quote = FALSE;

  for (; *in && *in != '\n'; in++) {
    if (*in == '"')
      quote = !quote;
    else if (!quote && *in == '#')
      break;
    else if (quote || !g_ascii_isspace (*in))
      g_string_append_c (out, *in);
  }
  return g_string_free (out, FALSE);
}

/* "media.name@equals:pulsesink probe" */
static void
rule_property (struct rule *r, const gchar *def)
{
  const gchar *at = strchr (def, '@'), *colon = at ? strchr (at, ':') : NULL;

  if (!colon)
    return;
  g_free (r->prop);
  g_free (r->method);
  g_free (r->arg);
  r->prop = g_strndup (def, at - def);
  r->method = g_strndup (at + 1, colon - at - 1);
  r->arg = g_strdup (colon + 1);
}

/* *p = a copy of v; the old value is freed (a key given twice). */
static void
set_str (gchar **p, const gchar *v)
{
  g_free (*p);
  *p = g_strdup (v);
}

static void
rule_add (WpSailfishPlugin *self, struct rule *r)
{
  /* As policy-enforcement: a rule must match on a property or a program. */
  if (r && r->group && (r->prop || r->exe))
    g_ptr_array_add (self->rules, r);
  else if (r)
    rule_free (r);
}

enum { SEC_OTHER, SEC_STREAM, SEC_GROUP, SEC_VARIABLE, SEC_DEVICE, SEC_CARD };

/* "$output_speaker" -> "output-speaker": the variables, as policy-enforcement. */
static const gchar *
resolve (WpSailfishPlugin *self, const gchar *v)
{
  for (gint i = 0; v && v[0] == '$' && i < 8; i++)
    v = g_hash_table_lookup (self->vars, v + 1);
  return v;
}

/* [device]: the port after "->"; [card]: the profile of the droid card
 * ("equals:$card"). A later section of the same type wins. */
static void
section_end (WpSailfishPlugin *self, gint kind, GHashTable *sec)
{
  const gchar *type = g_hash_table_lookup (sec, "type");
  const gchar *ports = g_hash_table_lookup (sec, "ports");
  const gchar *to = ports ? strstr (ports, "->") : NULL;
  const gchar *dir = g_hash_table_contains (sec, "sink") ? "sink" :
      g_hash_table_contains (sec, "source") ? "source" : NULL;

  if (type && kind == SEC_DEVICE && dir && to)
    g_hash_table_replace (self->ports, g_strdup_printf ("%s:%s", dir, type),
        g_strdup (to + 2));
  for (gint i = -1; type && kind == SEC_CARD && i < 4; i++) {
    g_autofree gchar *n = i < 0 ? g_strdup ("name") : g_strdup_printf ("name%d", i);
    g_autofree gchar *p = i < 0 ? g_strdup ("profile") : g_strdup_printf ("profile%d", i);
    const gchar *name = resolve (self, g_hash_table_lookup (sec, n));
    const gchar *card = resolve (self, "$card");

    if (name && card && g_str_has_prefix (name, "equals:") &&
        !g_strcmp0 (resolve (self, name + 7), card) && g_hash_table_lookup (sec, p))
      g_hash_table_replace (self->profiles, g_strdup (type),
          g_strdup (g_hash_table_lookup (sec, p)));
  }
  g_hash_table_remove_all (sec);
}

static void
load_xpolicy_file (WpSailfishPlugin *self, const gchar *path)
{
  g_autofree gchar *text = NULL;
  g_auto (GStrv) lines = NULL;
  g_autofree gchar *group = NULL;
  g_autoptr (GHashTable) sec = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  struct rule *r = NULL;
  gint kind = SEC_OTHER;

  if (!g_file_get_contents (path, &text, NULL, NULL))
    return;
  lines = g_strsplit (text, "\n", -1);
  for (gchar **l = lines; *l; l++) {
    g_autofree gchar *line = xpolicy_line (*l);
    gchar *eq = strchr (line, '=');

    if (line[0] == '[') {
      rule_add (self, r);
      section_end (self, kind, sec);
      kind = g_str_equal (line, "[stream]") ? SEC_STREAM :
          g_str_equal (line, "[group]") ? SEC_GROUP :
          g_str_equal (line, "[variable]") ? SEC_VARIABLE :
          g_str_equal (line, "[device]") ? SEC_DEVICE :
          g_str_equal (line, "[card]") ? SEC_CARD : SEC_OTHER;
      r = kind == SEC_STREAM ? g_new0 (struct rule, 1) : NULL;
      g_clear_pointer (&group, g_free);
      continue;
    }
    if (!eq)
      continue;
    *eq++ = '\0';
    if (kind == SEC_VARIABLE)
      g_hash_table_replace (self->vars, g_strdup (line), g_strdup (eq));
    else if (kind == SEC_DEVICE || kind == SEC_CARD)
      g_hash_table_replace (sec, g_strdup (line), g_strdup (eq));
    /* A key given twice in a section: the last one wins, the first is freed. */
    else if (kind == SEC_GROUP && g_str_equal (line, "name"))
      set_str (&group, eq);
    else if (kind == SEC_GROUP && g_str_equal (line, "flags") && group)
      g_hash_table_insert (self->flags, g_strdup (group), g_strdup (eq));
    else if (!r)
      continue;
    else if (g_str_equal (line, "exe"))
      set_str (&r->exe, eq);
    else if (g_str_equal (line, "sink"))
      set_str (&r->sink, eq);
    else if (g_str_equal (line, "group"))
      set_str (&r->group, eq);
    else if (g_str_equal (line, "property"))
      rule_property (r, eq);
    else if (g_str_equal (line, "name")) {
      set_str (&r->prop, "media.name");
      set_str (&r->method, "equals");
      set_str (&r->arg, eq);
    } else if (g_str_equal (line, "client") || g_str_equal (line, "user")) {
      /* not used on Sailfish; never let such a rule match all */
      g_clear_pointer (&r->group, g_free);
      rule_add (self, r);
      r = NULL;
    }
  }
  rule_add (self, r);
  section_end (self, kind, sec);
}

/* A file, or its .override; the main file first, then conf.d in order. */
static void
load_xpolicy_override (WpSailfishPlugin *self, const gchar *path)
{
  g_autofree gchar *ovr = g_strconcat (path, ".override", NULL);

  load_xpolicy_file (self, g_file_test (ovr, G_FILE_TEST_EXISTS) ? ovr : path);
}

static void
load_xpolicy (WpSailfishPlugin *self)
{
  g_autoptr (GDir) dir = g_dir_open (XPOLICY ".d", 0, NULL);
  g_autoptr (GPtrArray) files = g_ptr_array_new_with_free_func (g_free);
  const gchar *name;

  load_xpolicy_override (self, XPOLICY);
  while (dir && (name = g_dir_read_name (dir)))
    if (g_str_has_suffix (name, ".conf"))
      g_ptr_array_add (files, g_build_filename (XPOLICY ".d", name, NULL));
  g_ptr_array_sort_values (files, (GCompareFunc) g_strcmp0);
  for (guint i = 0; i < files->len; i++)
    load_xpolicy_override (self, files->pdata[i]);
  wp_info_object (self, "%u stream rules, %u device ports, %u card profiles",
      self->rules->len, g_hash_table_size (self->ports), g_hash_table_size (self->profiles));
}

static gboolean
prop_match (WpPipewireObject *o, const struct rule *r)
{
  const gchar *v;

  if (!r->prop || g_str_equal (r->method, "true") || g_str_equal (r->arg, "*"))
    return TRUE;
  if (!(v = wp_pipewire_object_get_property (o, r->prop)))
    return FALSE;
  if (g_str_equal (r->method, "equals"))
    return g_str_equal (v, r->arg);
  if (g_str_equal (r->method, "startswith"))
    return g_str_has_prefix (v, r->arg);
  if (g_str_equal (r->method, "matches"))
    return g_regex_match_simple (r->arg, v, 0, 0);
  return FALSE;
}

/* ohmd's apps first, then the rules in file order, else othermedia. The role
 * loopbacks are WirePlumber's own, in no group. */
static const gchar *
group_of (WpSailfishPlugin *self, WpPipewireObject *o)
{
  const gchar *app = wp_pipewire_object_get_property (o, "policy.application.id");
  const gchar *exe = wp_pipewire_object_get_property (o, "application.process.binary");

  if (!g_strcmp0 (wp_pipewire_object_get_property (o, "media.role"), "Loopback"))
    return NULL;
  for (guint i = 0; app && i < self->apps->len; i++) {
    struct rule *r = self->apps->pdata[i];
    if (g_str_equal (r->app_id, app) && prop_match (o, r))
      return r->group;
  }
  for (guint i = 0; i < self->rules->len; i++) {
    struct rule *r = self->rules->pdata[i];
    if ((!r->exe || !g_strcmp0 (r->exe, exe)) &&
        (!r->sink || !g_strcmp0 (r->sink, self->route)) && prop_match (o, r))
      return r->group;
  }
  return "othermedia";
}

static gboolean
has_flag (WpSailfishPlugin *self, const gchar *group, const gchar *flag)
{
  const gchar *flags = group ? g_hash_table_lookup (self->flags, group) : NULL;

  return flags && strstr (flags, flag);
}

/* The stream's "volume" (pulse apps leave it at 1, pw-cat --volume sets it). */
static gfloat
own_volume (WpNode *node)
{
  g_autoptr (WpIterator) it = wp_pipewire_object_enum_params_sync (
      WP_PIPEWIRE_OBJECT (node), "Props", NULL);
  GValue v = G_VALUE_INIT;
  gfloat vol = 1.0f;

  for (; it && wp_iterator_next (it, &v); g_value_unset (&v)) {
    g_autoptr (WpIterator) pit = wp_spa_pod_new_iterator (g_value_get_boxed (&v));
    GValue pv = G_VALUE_INIT;

    for (; pit && wp_iterator_next (pit, &pv); g_value_unset (&pv)) {
      const gchar *key = NULL;
      g_autoptr (WpSpaPod) val = NULL;

      if (wp_spa_pod_get_property (g_value_get_boxed (&pv), &key, &val) &&
          !g_strcmp0 (key, "volume"))
        wp_spa_pod_get_float (val, &vol);
    }
  }
  return vol;
}

/* As PulseAudio's volume factor, in its cubic scale; 0 silences. A stream is
 * touched only while limited: its own volume is kept, then given back. */
static void
apply_limit (WpSailfishPlugin *self, WpNode *node, const gchar *group)
{
  gpointer id = GUINT_TO_POINTER (wp_proxy_get_bound_id (WP_PROXY (node)));
  gpointer l = g_hash_table_lookup (self->limits, group);
  gdouble f = l && has_flag (self, group, "limit_volume") ?
      pow ((GPOINTER_TO_UINT (l) - 1) / 100.0, 3) : 1.0;
  gfloat *own = g_hash_table_lookup (self->own, id);
  gfloat v;

  if (f >= 1.0 && !own)
    return;
  if (!own) {
    own = g_new (gfloat, 1);
    *own = own_volume (node);
    g_hash_table_insert (self->own, id, own);
  }
  v = *own * f;
  if (f >= 1.0)
    g_hash_table_remove (self->own, id);
  wp_pipewire_object_set_param (WP_PIPEWIRE_OBJECT (node), "Props", 0,
      wp_spa_pod_new_object ("Spa:Pod:Object:Param:Props", "Props",
          "volume", "f", v, NULL));
}

static guint
group_size (GHashTable *streams, const gchar *group)
{
  GHashTableIter it;
  gpointer v;
  guint n = 0;

  g_hash_table_iter_init (&it, streams);
  while (g_hash_table_iter_next (&it, NULL, &v))
    n += g_str_equal (v, group);
  return n;
}

/* ohmd hears when the first alarm or ringtone stream comes, and the last goes. */
static void
media_notify (WpSailfishPlugin *self, const gchar *group, guint size, const gchar *state)
{
  if (!self->system || !has_flag (self, group, "media_notify") ||
      group_size (self->outputs, group) != size)
    return;
  wp_info_object (self, "told ohmd: %s %s", group, state);
  g_dbus_connection_emit_signal (self->system, NULL, OHM_PATH "/info", OHM_IFACE,
      "info", g_variant_new ("(ssss)", "media", "audio_playback", group, state), NULL);
}

/* group NULL: the stream is gone. */
static void
set_group (WpSailfishPlugin *self, WpNode *node, const gchar *group)
{
  const gchar *class = wp_pipewire_object_get_property (WP_PIPEWIRE_OBJECT (node), "media.class");
  gboolean output = !g_strcmp0 (class, "Stream/Output/Audio");
  GHashTable *streams = output ? self->outputs : self->inputs;
  gpointer id = GUINT_TO_POINTER (wp_proxy_get_bound_id (WP_PROXY (node)));
  g_autofree gchar *was = g_strdup (g_hash_table_lookup (streams, id));

  if (!streams || (!output && g_strcmp0 (class, "Stream/Input/Audio")))
    return;
  if (!g_strcmp0 (was, group))
    return;
  if (group)
    g_hash_table_insert (streams, id, g_strdup (group));
  else
    g_hash_table_remove (streams, id);
  if (group)
    wp_info_object (self, "stream %u '%s' (%s): %s", GPOINTER_TO_UINT (id),
        wp_pipewire_object_get_property (WP_PIPEWIRE_OBJECT (node), "media.name"),
        wp_pipewire_object_get_property (WP_PIPEWIRE_OBJECT (node), "application.process.binary"),
        group);
  if (group && output)
    apply_limit (self, node, group);
  if (!group)
    g_hash_table_remove (self->own, id);
  if (output) {
    media_notify (self, was, 0, "inactive");
    media_notify (self, group, 1, "active");
  }
}

static void
classify_all (WpSailfishPlugin *self)
{
  g_autoptr (WpIterator) it = wp_object_manager_new_iterator (self->nodes);
  GValue v = G_VALUE_INIT;

  for (; wp_iterator_next (it, &v); g_value_unset (&v)) {
    WpNode *node = g_value_get_object (&v);
    set_group (self, node, group_of (self, WP_PIPEWIRE_OBJECT (node)));
  }
}

/* --- ohmd --- */

static void
send_states (WpSailfishPlugin *self, const gchar *const *types, gint driver)
{
  GVariantBuilder b;

  g_variant_builder_init (&b, G_VARIANT_TYPE ("a(sii)"));
  for (; *types; types++)
    g_variant_builder_add (&b, "(sii)", *types, driver, -1);
  g_dbus_connection_call (self->system, OHM_NAME, "/com/sailfish/policy",
      "com.sailfish.policy", "deviceStateChangedMany", g_variant_new ("(a(sii))", &b),
      NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static void
send_ports (WpSailfishPlugin *self, const gchar *const *types, gint available)
{
  for (; *types; types++)
    g_dbus_connection_call (self->system, OHM_NAME, "/com/sailfish/policy",
        "com.sailfish.policy", "deviceStateChanged",
        g_variant_new ("(sii)", *types, -1, available),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

/* The jacks in "which" with their state now. */
static void
send_jacks (WpSailfishPlugin *self, guint which)
{
  for (guint i = 0; i < G_N_ELEMENTS (jack_types); i++)
    if (which & (1u << i))
      send_ports (self, (const gchar *const[]) { jack_types[i], NULL },
          (self->jacks >> i) & 1);
}

/* As PulseAudio after registering: all off, then what is there. */
static void
send_full_state (WpSailfishPlugin *self)
{
  send_states (self, bt_types, 0);
  send_states (self, droid_types, 0);
  send_states (self, droid_types, 1);
  if (self->bt) {
    send_states (self, a2dp_types, 1);
    send_states (self, sco_types, 1);
  }
  send_ports (self, unplugged, 0);
  send_jacks (self, self->jacks);
  if (self->usb)
    send_ports (self, (const gchar *const[]) { usb_types[self->usb - 1], NULL }, 1);
  send_ports (self, (const gchar *const[]) { "voicecall", NULL }, 1);
  wp_info_object (self, "device states sent to ohmd%s", self->bt ? " (Bluetooth on)" : "");
}

static void
update_bt (WpSailfishPlugin *self)
{
  /* The HFP profile swap takes the sink away for a moment: not "off" in a call. */
  gboolean bt = (self->bt && self->policy_mode && !g_str_equal (self->policy_mode, "normal")) ||
      any_node (self, "Audio/Sink", "bluez5", FALSE);

  if (bt == self->bt)
    return;
  self->bt = bt;
  if (self->registered) {
    send_states (self, a2dp_types, bt);
    send_states (self, sco_types, bt);
    wp_info_object (self, "Bluetooth %s, told ohmd", bt ? "on" : "off");
  }
}

static void
update_usb (WpSailfishPlugin *self)
{
  gint usb = any_node (self, "Audio/Sink", "alsa", FALSE) ?
      1 + any_node (self, "Audio/Source", "alsa", FALSE) : 0;

  if (usb == self->usb)
    return;
  if (self->registered) {
    if (self->usb)
      send_ports (self, (const gchar *const[]) { usb_types[self->usb - 1], NULL }, 0);
    if (usb)
      send_ports (self, (const gchar *const[]) { usb_types[usb - 1], NULL }, 1);
    wp_info_object (self, "USB audio %s, told ohmd", usb ? usb_types[usb - 1] : "off");
  }
  self->usb = usb;
}

/* The volume bar shows the call's steps for the length of a call. */
static void publish_call (WpSailfishPlugin *self);

static void
set_call (WpSailfishPlugin *self, gboolean call, gboolean voip)
{
  if (call == self->call && voip == self->voip)
    return;
  self->voip = call && voip;
  if (call != self->call) {
    self->call = call;
    if (!call)
      self->muted = FALSE;  /* the plugin lets the uplink go at the end of the call */
    wp_info_object (self, "call %s", call ? "active" : "inactive");
    emit (self, "CallStateChanged", g_variant_new ("(s)", call ? "active" : "inactive"));
    refresh_media (self);
  }
  publish_call (self);
  if (call_steps_active (self))
    send_call_volume (self);
  emit_steps (self);
  check_listening (self);
}

static void
set_emergency (WpSailfishPlugin *self, gboolean on)
{
  if (on == self->emergency)
    return;
  self->emergency = on;
  wp_info_object (self, "emergency call %s", on ? "active" : "inactive");
  send_call_volume (self);
  emit_steps (self);
}

static const gchar *
arg_str (GVariant *args, const gchar *key)
{
  GVariantIter it;
  const gchar *k;
  GVariant *v;

  g_variant_iter_init (&it, args);
  while (g_variant_iter_next (&it, "(&sv)", &k, &v)) {
    const gchar *str = g_variant_is_of_type (v, G_VARIANT_TYPE_STRING) ?
        g_variant_get_string (v, NULL) : NULL;
    gboolean match = g_str_equal (k, key);

    g_variant_unref (v);   /* the string lives on in args */
    if (match)
      return str;
  }
  return NULL;
}

static gint
arg_int (GVariant *args, const gchar *key, gint def)
{
  GVariantIter it;
  const gchar *k;
  GVariant *v;

  g_variant_iter_init (&it, args);
  while (g_variant_iter_next (&it, "(&sv)", &k, &v)) {
    gint n = g_variant_is_of_type (v, G_VARIANT_TYPE_INT32) ? g_variant_get_int32 (v) : def;
    gboolean match = g_str_equal (k, key);

    g_variant_unref (v);
    if (match)
      return n;
  }
  return def;
}

static void
set_limit (WpSailfishPlugin *self, const gchar *group, gint limit)
{
  gpointer old, id, g;
  GHashTableIter it;

  if (!group)
    return;
  limit = CLAMP (limit, 0, 100);
  old = g_hash_table_lookup (self->limits, group);
  if (GPOINTER_TO_UINT (old) == (guint) limit + 1)
    return;
  g_hash_table_insert (self->limits, g_strdup (group), GUINT_TO_POINTER (limit + 1));
  if (old || limit < 100)
    wp_info_object (self, "volume limit %s %d%%", group, limit);
  g_hash_table_iter_init (&it, self->outputs);
  while (g_hash_table_iter_next (&it, &id, &g)) {
    g_autoptr (WpNode) node = g_str_equal (g, group) ?
        wp_object_manager_lookup (self->nodes, WP_TYPE_NODE, WP_CONSTRAINT_TYPE_G_PROPERTY,
            "bound-id", "=u", GPOINTER_TO_UINT (id), NULL) : NULL;
    if (node)
      apply_limit (self, node, group);
  }
}

/* --- the policy's state: the "tenrai" metadata ---
 *
 * Tenrai's policy (policy.lua, in WirePlumber's own events) picks the card
 * profile, which is the HAL mode, and the routes. This module hands it what
 * only it knows: the cellular call (ohmd's context), the route the call
 * screen chose (ohmd's audio_route), and the jack. The policy answers with
 * its mode, call, voip or normal: the volume steps and the players follow it. */

static void
publish (WpSailfishPlugin *self, const gchar *key, const gchar *value)
{
  /* Its data, not every feature: WP_OBJECT_FEATURES_ALL is a mask of all
   * there could be, never all active, and nothing was ever written. */
  if (self->meta && (wp_object_get_active_features (WP_OBJECT (self->meta)) &
          WP_METADATA_FEATURE_DATA))
    wp_metadata_set (WP_METADATA (self->meta), 0, key, "Spa:String", value);
}

static gboolean
cellular (WpSailfishPlugin *self)
{
  return self->call && !self->voip;
}

static void
publish_call (WpSailfishPlugin *self)
{
  publish (self, "call", cellular (self) ? "cellular" : "none");
  publish (self, "call.route", cellular (self) && self->ohmd_sink ? self->ohmd_sink : "");
}

static void
publish_jack (WpSailfishPlugin *self)
{
  publish (self, "jack", self->jacks ? jack_types[self->jacks - 1] : "none");
}

/* ohmd's route. Tenrai's policy picks the routes; ohmd's sink in a cellular
 * call is the call screen's choice (speaker, Bluetooth, earpiece). */
static void
set_route (WpSailfishPlugin *self, const gchar *type, const gchar *device)
{
  if (g_strcmp0 (type, "sink") || !device || !g_strcmp0 (device, self->ohmd_sink))
    return;
  g_free (self->ohmd_sink);
  self->ohmd_sink = g_strdup (device);
  wp_debug_object (self, "ohmd's route: %s", device);
  publish_call (self);
}

/* The steps' route, as PulseAudio's mode directories name it, from the card's
 * output route. */
static const gchar *
mode_of_port (const gchar *port)
{
  if (!g_strcmp0 (port, "output-speaker"))
    return "ihf";
  if (!g_strcmp0 (port, "output-earpiece"))
    return "hp";
  if (!g_strcmp0 (port, "output-wired_headset") || !g_strcmp0 (port, "output-wired_headphone"))
    return "lineout";
  if (!g_strcmp0 (port, "output-bluetooth_sco"))
    return "btmono";
  return NULL;
}

static void
on_card_params (WpPipewireObject *card, const gchar *id, WpSailfishPlugin *self)
{
  g_autoptr (WpIterator) it = NULL;
  GValue v = G_VALUE_INIT;
  const gchar *mode = NULL;

  if (!g_str_equal (id, "Route"))
    return;
  it = wp_pipewire_object_enum_params_sync (card, "Route", NULL);
  for (; it && wp_iterator_next (it, &v); g_value_unset (&v)) {
    const gchar *name = NULL;
    gint d = -1;

    if (wp_spa_pod_get_object (g_value_get_boxed (&v), NULL,
            "name", "s", &name, "device", "i", &d, NULL) && d == 0)
      mode = mode_of_port (name);
  }
  if (!mode || !g_strcmp0 (mode, self->mode))
    return;
  g_free (self->mode);
  self->mode = g_strdup (mode);
  update_sink (self);
}

static void
on_card_added (WpObjectManager *om, WpPipewireObject *card, WpSailfishPlugin *self)
{
  g_signal_connect_object (card, "params-changed", G_CALLBACK (on_card_params), self, 0);
  on_card_params (card, "Route", self);
}

/* --- the music players (MPRIS) ---
 * In a call the call's role corks the music's link; the player itself is told
 * too, so that it shows paused and does not run on in silence. After the call
 * only the players this paused play again, and not one the user played or
 * stopped meanwhile. Headphones pulled out: the players pause, and stay so. */

#define MPRIS_PATH "/org/mpris/MediaPlayer2"
#define MPRIS_PLAYER "org.mpris.MediaPlayer2.Player"
#define DBUS "org.freedesktop.DBus"

struct player {
  WpSailfishPlugin *self;
  gchar *owner;             /* its unique bus name */
  gboolean resume;          /* paused for a call: plays after it */
  gboolean told;            /* it said Paused since */
  GDBusConnection *bus;
  guint sub;
};

static void
player_free (struct player *p)
{
  if (p->sub)
    g_dbus_connection_signal_unsubscribe (p->bus, p->sub);
  g_clear_object (&p->bus);
  g_free (p->owner);
  g_free (p);
}

static gboolean
in_call (WpSailfishPlugin *self)
{
  return self->policy_mode && !g_str_equal (self->policy_mode, "normal");
}

static void
player_call (struct player *p, const gchar *method)
{
  g_dbus_connection_call (p->bus, p->owner, MPRIS_PATH, MPRIS_PLAYER, method, NULL, NULL,
      G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

/* A player paused for a call changed: the user's own play or stop makes it theirs. */
static void
on_player_changed (GDBusConnection *bus, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *signal, GVariant *args, gpointer data)
{
  struct player *p = data;
  g_autoptr (GVariant) changed = NULL;
  const gchar *status;

  if (!g_variant_is_of_type (args, G_VARIANT_TYPE ("(sa{sv}as)")))
    return;
  changed = g_variant_get_child_value (args, 1);
  if (!g_variant_lookup (changed, "PlaybackStatus", "&s", &status))
    return;
  if (g_str_equal (status, "Paused")) {
    p->told = TRUE;
  } else if (p->told) {
    wp_info_object (p->self, "call: %s is the user's again (%s)", p->owner, status);
    g_ptr_array_remove (p->self->paused, p);
  }
}

static void
on_player_status (GObject *bus, GAsyncResult *res, gpointer data)
{
  struct player *p = data;
  WpSailfishPlugin *self = p->self;
  g_autoptr (GVariant) r = g_dbus_connection_call_finish (G_DBUS_CONNECTION (bus), res, NULL);
  g_autoptr (GVariant) v = NULL;

  if (r)
    g_variant_get (r, "(v)", &v);
  /* The call may be over by now. */
  if (v && g_variant_is_of_type (v, G_VARIANT_TYPE_STRING) &&
      g_str_equal (g_variant_get_string (v, NULL), "Playing") &&
      (!p->resume || in_call (self))) {
    wp_info_object (self, "%s: pausing %s", p->resume ? "call" : "unplugged", p->owner);
    if (p->resume) {
      p->sub = g_dbus_connection_signal_subscribe (p->bus, p->owner,
          DBUS ".Properties", "PropertiesChanged", MPRIS_PATH, MPRIS_PLAYER,
          G_DBUS_SIGNAL_FLAGS_NONE, on_player_changed, p, NULL);
      g_ptr_array_add (self->paused, p);
    }
    player_call (p, "Pause");
    if (p->resume)
      p = NULL;
  }
  if (p)
    player_free (p);
  g_object_unref (self);
}

static void
on_player_owner (GObject *bus, GAsyncResult *res, gpointer data)
{
  struct player *p = data;
  g_autoptr (GVariant) r = g_dbus_connection_call_finish (G_DBUS_CONNECTION (bus), res, NULL);

  if (!r) {
    g_object_unref (p->self);
    player_free (p);
    return;
  }
  g_variant_get (r, "(s)", &p->owner);
  g_dbus_connection_call (p->bus, p->owner, MPRIS_PATH, DBUS ".Properties", "Get",
      g_variant_new ("(ss)", MPRIS_PLAYER, "PlaybackStatus"), G_VARIANT_TYPE ("(v)"),
      G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_player_status, p);
}

struct pause {
  WpSailfishPlugin *self;
  gboolean resume;
};

static void
on_bus_names (GObject *bus, GAsyncResult *res, gpointer data)
{
  g_autofree struct pause *all = data;
  g_autoptr (WpSailfishPlugin) self = all->self;
  g_autoptr (GVariant) r = g_dbus_connection_call_finish (G_DBUS_CONNECTION (bus), res, NULL);
  g_autoptr (GVariantIter) names = NULL;
  const gchar *name;

  if (!r)
    return;
  g_variant_get (r, "(as)", &names);
  while (g_variant_iter_next (names, "&s", &name)) {
    struct player *p;

    if (!g_str_has_prefix (name, "org.mpris.MediaPlayer2."))
      continue;
    p = g_new0 (struct player, 1);
    p->self = g_object_ref (self);
    p->resume = all->resume;
    p->bus = g_object_ref (G_DBUS_CONNECTION (bus));
    g_dbus_connection_call (p->bus, DBUS, "/org/freedesktop/DBus", DBUS, "GetNameOwner",
        g_variant_new ("(s)", name), G_VARIANT_TYPE ("(s)"),
        G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_player_owner, p);
  }
}

/* Pause what plays; resume: until the call is over. */
static void
pause_players (WpSailfishPlugin *self, gboolean resume)
{
  g_autoptr (GDBusConnection) bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
  struct pause *all;

  if (!bus)
    return;
  all = g_new0 (struct pause, 1);
  all->self = g_object_ref (self);
  all->resume = resume;
  g_dbus_connection_call (bus, DBUS, "/org/freedesktop/DBus", DBUS, "ListNames",
      NULL, G_VARIANT_TYPE ("(as)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_bus_names, all);
}

static void
resume_players (WpSailfishPlugin *self)
{
  for (guint i = 0; i < self->paused->len; i++) {
    wp_info_object (self, "call over: playing %s", ((struct player *) self->paused->pdata[i])->owner);
    player_call (self->paused->pdata[i], "Play");
  }
  g_ptr_array_set_size (self->paused, 0);
}

/* The policy's mode changed: other steps (VoIP has its own), the players. */
static void
set_policy_mode (WpSailfishPlugin *self, const gchar *mode)
{
  gboolean was = in_call (self);

  if (!mode || !g_strcmp0 (mode, self->policy_mode))
    return;
  g_free (self->policy_mode);
  self->policy_mode = g_strdup (mode);
  wp_info_object (self, "policy: %s", mode);
  if (in_call (self) && !was)
    pause_players (self, TRUE);
  else if (!in_call (self) && was)
    resume_players (self);
  g_clear_pointer (&self->route, g_free);   /* reload the steps */
  update_sink (self);
  update_bt (self);
}

static void
on_meta_changed (WpMetadata *m, guint32 subject, const gchar *key, const gchar *type,
    const gchar *value, WpSailfishPlugin *self)
{
  if (subject == 0 && !g_strcmp0 (key, "mode"))
    set_policy_mode (self, value);
}

static void
on_meta_activated (GObject *o, GAsyncResult *res, gpointer data)
{
  WpSailfishPlugin *self = data;
  g_autoptr (GError) error = NULL;

  if (!wp_object_activate_finish (WP_OBJECT (o), res, &error)) {
    wp_warning_object (self, "tenrai metadata: %s", error->message);
    return;
  }
  publish_call (self);
  publish_jack (self);
}

static void
handle_action (WpSailfishPlugin *self, const gchar *name, GVariant *args)
{
  const gchar *var, *val;

  if (g_str_equal (name, OHM_IFACE ".volume_limit")) {
    set_limit (self, arg_str (args, "group"), arg_int (args, "limit", 100));
    return;
  }
  if (g_str_equal (name, OHM_IFACE ".audio_route")) {
    set_route (self, arg_str (args, "type"), arg_str (args, "device"));
    return;
  }
  if (!g_str_equal (name, OHM_IFACE ".context")) {
    /* cork: the apps' resource policy */
    /* The microphone button: one audio_mute for the call's source, "voicecall". */
    if (g_str_equal (name, OHM_IFACE ".audio_mute") && self->call &&
        !g_strcmp0 (arg_str (args, "device"), "voicecall")) {
      gboolean mute = !g_strcmp0 (arg_str (args, "mute"), "muted");

      if (mute != self->muted) {
        self->muted = mute;
        send_droid_param (self, "droid.uplink-mute", mute ? "on" : "off");
        wp_info_object (self, "microphone %s", mute ? "muted" : "on");
      }
      return;
    }
    if (!g_str_equal (name, OHM_IFACE ".audio_mute")) {
      g_autofree gchar *text = g_variant_print (args, FALSE);
      wp_debug_object (self, "%s %s", name + strlen (OHM_IFACE "."), text);
    }
    return;
  }
  var = arg_str (args, "variable");
  val = arg_str (args, "value");
  if (!var || !val)
    return;
  wp_debug_object (self, "context %s = %s", var, val);
  if (g_str_equal (var, "call"))
    set_call (self, g_str_equal (val, "outgoing") || g_str_equal (val, "active") ||
        g_str_equal (val, "voip"), g_str_equal (val, "voip"));
  else if (g_str_equal (var, "emergency_call"))
    set_emergency (self, g_str_equal (val, "active"));
  else if (g_str_equal (var, "media_state") && val[0] != 't') {
    g_free (self->policy_media);
    self->policy_media = g_strdup (val);
    refresh_media (self);
  }
}

static void
on_actions (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *signal, GVariant *params, gpointer data)
{
  WpSailfishPlugin *self = data;
  g_autoptr (GVariantIter) acts = NULL;
  const gchar *name;
  GVariantIter *list;
  guint32 txid;

  if (!g_variant_is_of_type (params, G_VARIANT_TYPE ("(ua{saa(sv)})")))
    return;
  g_variant_get (params, "(ua{saa(sv)})", &txid, &acts);
  while (g_variant_iter_loop (acts, "{&saa(sv)}", &name, &list)) {
    GVariant *args;
    while (g_variant_iter_loop (list, "@a(sv)", &args))
      handle_action (self, name, args);
  }
  /* ohmd waits for a status only when the transaction id is not 0. */
  if (txid)
    g_dbus_connection_emit_signal (c, NULL, OHM_DECISION, OHM_IFACE, "status",
        g_variant_new ("(uu)", txid, 1), NULL);
}

static void
on_stream_info (GDBusConnection *c, const gchar *sender, const gchar *path,
    const gchar *iface, const gchar *signal, GVariant *params, gpointer data)
{
  WpSailfishPlugin *self = data;
  const gchar *oper, *group, *app_id, *arg, *method, *prop;
  guint32 txid;
  struct rule *r;

  if (!g_variant_is_of_type (params, G_VARIANT_TYPE ("(ussssss)")))
    return;
  g_variant_get (params, "(u&s&s&s&s&s&s)", &txid, &oper, &group, &app_id, &arg,
      &method, &prop);
  wp_info_object (self, "ohmd: %s app %s in %s", oper, app_id, group);
  for (guint i = self->apps->len; i > 0; i--) {
    r = self->apps->pdata[i - 1];
    if (g_str_equal (r->app_id, app_id) && !g_strcmp0 (r->prop, prop) &&
        !g_strcmp0 (r->arg, arg))
      g_ptr_array_remove_index (self->apps, i - 1);
  }
  if (g_str_equal (oper, "register")) {
    r = g_new0 (struct rule, 1);
    r->app_id = g_strdup (app_id);
    r->prop = g_strdup (prop);
    r->method = g_strdup (method);
    r->arg = g_strdup (arg);
    r->group = g_strdup (group);
    g_ptr_array_add (self->apps, r);
  }
  classify_all (self);
}

static void
on_registered (GObject *src, GAsyncResult *res, gpointer data)
{
  g_autoptr (GError) error = NULL;
  g_autoptr (GVariant) reply =
      g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &error);
  WpSailfishPlugin *self;

  if (g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  self = data;
  if (!reply) {
    wp_warning_object (self, "ohmd refused the registration: %s", error->message);
    return;
  }
  wp_info_object (self, "registered with ohmd");
  self->registered = TRUE;
  send_full_state (self);
}

static void
on_ohm_appeared (GDBusConnection *c, const gchar *name, const gchar *owner, gpointer data)
{
  WpSailfishPlugin *self = data;
  const gchar *const signals[] = { "audio_actions", NULL };

  g_dbus_connection_call (c, OHM_NAME, OHM_PATH, OHM_IFACE, "register",
      g_variant_new ("(s^as)", "pulseaudio", signals), NULL,
      G_DBUS_CALL_FLAGS_NONE, 10000, self->cancel, on_registered, self);
}

static void
on_ohm_vanished (GDBusConnection *c, const gchar *name, gpointer data)
{
  WpSailfishPlugin *self = data;

  if (self->registered)
    wp_notice_object (self, "ohmd is gone");
  self->registered = FALSE;
}

static void
start_ohm (WpSailfishPlugin *self)
{
  g_autoptr (GError) error = NULL;

  self->system = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, &error);
  if (!self->system) {
    wp_warning_object (self, "no system bus, no ohmd: %s", error->message);
    return;
  }
  self->cancel = g_cancellable_new ();
  g_dbus_connection_call (self->system, MCE_NAME, MCE_PATH, MCE_IFACE,
      "req_cpu_keepalive_period", g_variant_new ("(s)", NAME), G_VARIANT_TYPE ("(i)"),
      G_DBUS_CALL_FLAGS_NONE, -1, self->cancel, on_keepalive_period, self);
  self->actions_sub = g_dbus_connection_signal_subscribe (self->system, NULL,
      OHM_IFACE, "audio_actions", OHM_DECISION, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
      on_actions, self, NULL);
  self->info_sub = g_dbus_connection_signal_subscribe (self->system, NULL,
      OHM_IFACE, "stream_info", NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
      on_stream_info, self, NULL);
  self->ohm_watch = g_bus_watch_name_on_connection (self->system, OHM_NAME,
      G_BUS_NAME_WATCHER_FLAGS_NONE, on_ohm_appeared, on_ohm_vanished, self, NULL);
}

static void
stop_ohm (WpSailfishPlugin *self)
{
  if (self->cancel)
    g_cancellable_cancel (self->cancel);
  g_clear_object (&self->cancel);
  if (self->ohm_watch)
    g_bus_unwatch_name (self->ohm_watch);
  if (self->system) {
    if (self->actions_sub)
      g_dbus_connection_signal_unsubscribe (self->system, self->actions_sub);
    if (self->info_sub)
      g_dbus_connection_signal_unsubscribe (self->system, self->info_sub);
  }
  self->ohm_watch = self->actions_sub = self->info_sub = 0;
  self->registered = FALSE;
  g_clear_object (&self->system);
}

/* --- plugin --- */

static void
on_node_state (WpNode *node, WpNodeState old, WpNodeState new, WpSailfishPlugin *self)
{
  update_media (self);
}

static void
on_node_added (WpObjectManager *om, WpNode *node, WpSailfishPlugin *self)
{
  struct entry *e = entry_of_node (self, WP_PIPEWIRE_OBJECT (node));

  g_signal_connect_object (node, "state-changed", G_CALLBACK (on_node_state), self, 0);
  set_group (self, node, group_of (self, WP_PIPEWIRE_OBJECT (node)));
  if (e)
    apply_entry_to (self, WP_PIPEWIRE_OBJECT (node), e);
}

static void
on_node_removed (WpObjectManager *om, WpNode *node, WpSailfishPlugin *self)
{
  set_group (self, node, NULL);
}

static void
on_nodes_installed (WpObjectManager *om, WpSailfishPlugin *self)
{
  update_sink (self);
  update_media (self);
  update_bt (self);
  update_usb (self);
}

/* --- the wired jack --- */

#define LONGS(n) ((n) / (8 * sizeof (gulong)) + 1)
#define HAS_BIT(a, bit) (((a)[(bit) / (8 * sizeof (gulong))] >> ((bit) % (8 * sizeof (gulong)))) & 1)

/* As droid-extevdev.c: plugged with a mic is a headset, without one headphones. */
static void
jack_update (WpSailfishPlugin *self)
{
  gulong sw[LONGS (SW_MAX)] = { 0 };
  guint jacks = 0, changed;

  if (ioctl (self->jack_fd, EVIOCGSW (sizeof sw), sw) < 0) {
    wp_warning_object (self, "jack: cannot read its state: %s", g_strerror (errno));
    return;
  }
  if (HAS_BIT (sw, SW_HEADPHONE_INSERT) || HAS_BIT (sw, SW_LINEOUT_INSERT))
    jacks = HAS_BIT (sw, SW_MICROPHONE_INSERT) ? 2 : 1;
  changed = jacks ^ self->jacks;
  if (!changed)
    return;
  /* Pulled out while the sound was there (not on Bluetooth or USB). */
  if (!jacks && !self->sink_bt && g_strcmp0 (self->route, "usbaudio")) {
    g_ptr_array_set_size (self->paused, 0);   /* nor after a call */
    pause_players (self, FALSE);
  }
  self->jacks = jacks;
  wp_info_object (self, "jack: %s", jacks ? jack_types[jacks - 1] : "nothing plugged");
  publish_jack (self);
  if (self->registered)
    send_jacks (self, changed);
}

static gboolean
on_jack_event (gint fd, GIOCondition cond, gpointer data)
{
  WpSailfishPlugin *self = data;
  struct input_event ev[16];

  if (cond & (G_IO_ERR | G_IO_HUP)) {
    wp_warning_object (self, "jack: input device gone");
    close (self->jack_fd);
    self->jack_fd = -1;
    self->jack_watch = 0;
    return G_SOURCE_REMOVE;
  }
  while (read (fd, ev, sizeof ev) > 0)
    ;
  jack_update (self);
  return G_SOURCE_CONTINUE;
}

/* The input device with a headphone switch: the sound card's "Headset Jack". */
static void
jack_open (WpSailfishPlugin *self)
{
  g_autoptr (GDir) dir = g_dir_open ("/dev/input", 0, NULL);
  const gchar *name;

  self->jack_fd = -1;
  while (dir && (name = g_dir_read_name (dir))) {
    g_autofree gchar *path = NULL;
    gulong ev[LONGS (EV_MAX)] = { 0 }, sw[LONGS (SW_MAX)] = { 0 };
    gint fd;

    if (!g_str_has_prefix (name, "event"))
      continue;
    path = g_build_filename ("/dev/input", name, NULL);
    fd = open (path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
      wp_debug_object (self, "jack: cannot open %s: %s", path, g_strerror (errno));
      continue;
    }
    if (ioctl (fd, EVIOCGBIT (0, sizeof ev), ev) >= 0 && HAS_BIT (ev, EV_SW)
        && ioctl (fd, EVIOCGBIT (EV_SW, sizeof sw), sw) >= 0
        && HAS_BIT (sw, SW_HEADPHONE_INSERT)) {
      self->jack_fd = fd;
      self->jack_watch = g_unix_fd_add (fd, G_IO_IN | G_IO_ERR | G_IO_HUP,
          on_jack_event, self);
      wp_info_object (self, "jack: watching %s", path);
      jack_update (self);
      return;
    }
    close (fd);
  }
  wp_notice_object (self, "jack: no headphone jack found");
}

static void
jack_close (WpSailfishPlugin *self)
{
  if (self->jack_watch)
    g_source_remove (self->jack_watch);
  self->jack_watch = 0;
  if (self->jack_fd >= 0)
    close (self->jack_fd);
  self->jack_fd = -1;
  self->jacks = 0;
}

static void
wp_sailfish_plugin_enable (WpPlugin *plugin, WpTransition *transition)
{
  WpSailfishPlugin *self = WP_SAILFISH_PLUGIN (plugin);
  g_autoptr (WpCore) core = wp_object_get_core (WP_OBJECT (self));
  g_autoptr (GError) error = NULL;

  self->mixer = wp_plugin_find (core, "mixer-api");
  self->defaults = wp_plugin_find (core, "default-nodes-api");
  if (!self->mixer || !self->defaults) {
    wp_transition_return_error (transition, g_error_new (WP_DOMAIN_LIBRARY,
        WP_LIBRARY_ERROR_INVARIANT, "sailfish needs mixer-api and default-nodes-api"));
    return;
  }

  self->media_state = g_strdup ("inactive");
  self->mv_info = g_dbus_node_info_new_for_xml (mv_xml, NULL);
  self->lookup_info = g_dbus_node_info_new_for_xml (lookup_xml, NULL);
  self->sr_info = g_dbus_node_info_new_for_xml (sr_xml, NULL);
  self->ril_info = g_dbus_node_info_new_for_xml (ril_xml, NULL);
  load_safe_modes (self);
  self->state = wp_state_new (NAME);
  self->saved = wp_state_load (self->state);
  self->clamped = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->entries = g_ptr_array_new_with_free_func ((GDestroyNotify) entry_free);
  load_entries (self);
  {
    const gchar *l = wp_properties_get (self->saved, "listening");
    self->listen_count = l ? g_ascii_strtoll (l, NULL, 10) * G_USEC_PER_SEC : 0;
    if (self->listen_count > self->listen_limit)
      self->listen_count = 0;
  }
  self->rules = g_ptr_array_new_with_free_func ((GDestroyNotify) rule_free);
  self->apps = g_ptr_array_new_with_free_func ((GDestroyNotify) rule_free);
  self->flags = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  self->limits = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  self->own = g_hash_table_new_full (NULL, NULL, NULL, g_free);
  self->outputs = g_hash_table_new_full (NULL, NULL, NULL, g_free);
  self->inputs = g_hash_table_new_full (NULL, NULL, NULL, g_free);
  self->vars = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  self->ports = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  self->profiles = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  load_xpolicy (self);

  if (!start_server (self, &error)) {
    wp_transition_return_error (transition, g_steal_pointer (&error));
    return;
  }
  self->owner_id = g_bus_own_name (G_BUS_TYPE_SESSION, "org.pulseaudio.Server",
      G_BUS_NAME_OWNER_FLAGS_NONE, on_bus_acquired, NULL, on_name_lost, self, NULL);
  /* ngfd asks under PulseAudio's other name; the object is the same. */
  self->owner_id2 = g_bus_own_name (G_BUS_TYPE_SESSION, "org.PulseAudio1",
      G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL, NULL);

  self->nodes = wp_object_manager_new ();
  wp_object_manager_add_interest (self->nodes, WP_TYPE_NODE, NULL);
  wp_object_manager_request_object_features (self->nodes, WP_TYPE_NODE,
      WP_PIPEWIRE_OBJECT_FEATURES_MINIMAL | WP_PIPEWIRE_OBJECT_FEATURE_PARAM_PROPS);
  g_signal_connect_object (self->nodes, "installed",
      G_CALLBACK (on_nodes_installed), self, 0);
  g_signal_connect_object (self->nodes, "objects-changed",
      G_CALLBACK (on_nodes_installed), self, 0);
  g_signal_connect_object (self->nodes, "object-added",
      G_CALLBACK (on_node_added), self, 0);
  g_signal_connect_object (self->nodes, "object-removed",
      G_CALLBACK (on_node_removed), self, 0);
  wp_core_install_object_manager (core, self->nodes);

  self->cards = wp_object_manager_new ();
  wp_object_manager_add_interest (self->cards, WP_TYPE_DEVICE,
      WP_CONSTRAINT_TYPE_PW_PROPERTY, "device.api", "=s", "droid-hal", NULL);
  wp_object_manager_request_object_features (self->cards, WP_TYPE_DEVICE,
      WP_PIPEWIRE_OBJECT_FEATURES_ALL);
  g_signal_connect_object (self->cards, "object-added",
      G_CALLBACK (on_card_added), self, 0);
  wp_core_install_object_manager (core, self->cards);

  self->paused = g_ptr_array_new_with_free_func ((GDestroyNotify) player_free);
  self->meta = wp_impl_metadata_new_full (core, "tenrai", NULL);
  g_signal_connect_object (self->meta, "changed", G_CALLBACK (on_meta_changed), self, 0);
  wp_object_activate (WP_OBJECT (self->meta), WP_OBJECT_FEATURES_ALL, NULL,
      on_meta_activated, self);

  g_signal_connect_object (self->mixer, "changed", G_CALLBACK (on_mixer_changed), self, 0);
  g_signal_connect_object (self->defaults, "changed", G_CALLBACK (on_defaults_changed), self, 0);

  jack_open (self);
  start_ohm (self);
  wp_object_update_features (WP_OBJECT (self), WP_PLUGIN_FEATURE_ENABLED, 0);
}

static void
wp_sailfish_plugin_disable (WpPlugin *plugin)
{
  WpSailfishPlugin *self = WP_SAILFISH_PLUGIN (plugin);

  if (self->listen_timer) {
    pause_listening (self);
    wp_state_save (self->state, self->saved, NULL);
  }
  if (self->keepalive) {
    g_clear_handle_id (&self->keepalive, g_source_remove);
    mce_call (self, "req_cpu_keepalive_stop");
  }
  stop_ohm (self);
  jack_close (self);
  if (self->owner_id)
    g_bus_unown_name (self->owner_id);
  if (self->owner_id2)
    g_bus_unown_name (self->owner_id2);
  self->owner_id = self->owner_id2 = 0;
  if (self->server)
    g_dbus_server_stop (self->server);
  g_clear_object (&self->server);
  g_list_free_full (self->peers, (GDestroyNotify) peer_free);
  self->peers = NULL;
  if (self->socket_path)
    g_unlink (self->socket_path);
  g_clear_pointer (&self->socket_path, g_free);
  g_clear_pointer (&self->address, g_free);
  g_clear_pointer (&self->route, g_free);
  g_clear_pointer (&self->policy_media, g_free);
  g_clear_pointer (&self->media_state, g_free);
  self->call = self->voip = self->emergency = self->playing = self->bt = FALSE;
  g_clear_pointer (&self->saved, wp_properties_unref);
  g_clear_pointer (&self->clamped, g_hash_table_unref);
  g_clear_object (&self->state);
  g_clear_pointer (&self->safe_modes, g_strfreev);
  g_clear_pointer (&self->listen_roles, g_strfreev);
  self->listen_told = FALSE;
  g_clear_pointer (&self->rules, g_ptr_array_unref);
  g_clear_pointer (&self->apps, g_ptr_array_unref);
  g_clear_pointer (&self->flags, g_hash_table_unref);
  g_clear_pointer (&self->limits, g_hash_table_unref);
  g_clear_pointer (&self->own, g_hash_table_unref);
  g_clear_pointer (&self->outputs, g_hash_table_unref);
  g_clear_pointer (&self->inputs, g_hash_table_unref);
  g_clear_pointer (&self->vars, g_hash_table_unref);
  g_clear_pointer (&self->ports, g_hash_table_unref);
  g_clear_pointer (&self->profiles, g_hash_table_unref);
  g_clear_pointer (&self->ohmd_sink, g_free);
  g_clear_pointer (&self->mode, g_free);
  g_clear_pointer (&self->policy_mode, g_free);
  g_clear_pointer (&self->paused, g_ptr_array_unref);
  if (self->meta)
    g_signal_handlers_disconnect_by_data (self->meta, self);
  g_clear_object (&self->meta);
  g_clear_object (&self->cards);
  g_clear_pointer (&self->mv_info, g_dbus_node_info_unref);
  g_clear_pointer (&self->lookup_info, g_dbus_node_info_unref);
  g_clear_pointer (&self->sr_info, g_dbus_node_info_unref);
  g_clear_pointer (&self->ril_info, g_dbus_node_info_unref);
  g_clear_pointer (&self->entries, g_ptr_array_unref);
  g_clear_object (&self->nodes);
  if (self->mixer)
    g_signal_handlers_disconnect_by_data (self->mixer, self);
  if (self->defaults)
    g_signal_handlers_disconnect_by_data (self->defaults, self);
  g_clear_object (&self->mixer);
  g_clear_object (&self->defaults);
  self->sink = self->step_node = 0;

  wp_object_update_features (WP_OBJECT (self), 0, WP_PLUGIN_FEATURE_ENABLED);
}

static void
wp_sailfish_plugin_init (WpSailfishPlugin *self)
{
  self->jack_fd = -1;
  self->keepalive_period = 60;
}

static void
wp_sailfish_plugin_class_init (WpSailfishPluginClass *klass)
{
  WpPluginClass *plugin_class = (WpPluginClass *) klass;

  plugin_class->enable = wp_sailfish_plugin_enable;
  plugin_class->disable = wp_sailfish_plugin_disable;
}

WP_PLUGIN_EXPORT GObject *
wireplumber__module_init (WpCore *core, WpSpaJson *args, GError **error)
{
  return G_OBJECT (g_object_new (wp_sailfish_plugin_get_type (),
      "name", NAME,
      "core", core,
      NULL));
}
