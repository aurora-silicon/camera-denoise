/* SPDX-License-Identifier: MIT */
/*
 * PipeWire client control helper for aurora-camera-denoise (--ctl).
 * Queries and updates camera.framing, camera.zoom, and camera.background
 * on published aurora_camera_denoise output nodes without requiring users
 * to hand-craft pw-dump / pw-cli commands.
 */
#include "ctl.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pipewire/pipewire.h>
#include <spa/param/props.h>
#include <spa/pod/iter.h>
#include <spa/pod/parser.h>
#include <spa/utils/dict.h>

#define OWN_PROP "aurora.camera-denoise"
#define CTL_MAX_NODES 32
#define CTL_TIMEOUT_SEC 5
#define CTL_VERIFY_STEP_MS 50
#define CTL_VERIFY_MAX_STEPS 10

static void set_err(char *err, size_t err_sz, const char *msg)
{
	if (err && err_sz)
		snprintf(err, err_sz, "%s", msg ? msg : "error");
}

static bool parse_float_exact(const char *s, float *out)
{
	char *end = NULL;
	double v;

	if (!s || !*s)
		return false;
	errno = 0;
	v = strtod(s, &end);
	if (errno || !end || *end != '\0' || !isfinite(v))
		return false;
	*out = (float)v;
	return true;
}

int cdn_ctl_parse(const char *spec, struct cdn_ctl_req *req, char *err, size_t err_sz)
{
	const char *p;

	if (!spec || !*spec || !req) {
		set_err(err, err_sz, "empty control command");
		return -EINVAL;
	}
	memset(req, 0, sizeof(*req));
	if (!strcmp(spec, "status")) {
		req->status_only = true;
		return 0;
	}

	p = spec;
	while (*p) {
		const char *comma = strchr(p, ',');
		size_t tok_len = comma ? (size_t)(comma - p) : strlen(p);
		const char *eq;
		size_t klen, vlen;
		char key[32];
		char val[CDN_CTL_PATH_MAX + 16];

		if (tok_len == 0) {
			set_err(err, err_sz, "empty item in control command");
			return -EINVAL;
		}
		eq = memchr(p, '=', tok_len);
		if (!eq) {
			set_err(err, err_sz, "expected 'status' or key=value[,key=value...]");
			return -EINVAL;
		}
		klen = (size_t)(eq - p);
		vlen = tok_len - klen - 1;
		if (klen == 0 || klen >= sizeof(key) || vlen == 0 || vlen >= sizeof(val)) {
			set_err(err, err_sz, "invalid control key or value length");
			return -EINVAL;
		}
		memcpy(key, p, klen);
		key[klen] = '\0';
		memcpy(val, eq + 1, vlen);
		val[vlen] = '\0';

		if (!strcmp(key, "framing")) {
			if (req->framing != CDN_CTL_FRAMING_KEEP) {
				set_err(err, err_sz, "duplicate 'framing' control");
				return -EINVAL;
			}
			if (!strcmp(val, "on") || !strcmp(val, "true") || !strcmp(val, "1"))
				req->framing = CDN_CTL_FRAMING_ON;
			else if (!strcmp(val, "off") || !strcmp(val, "false") || !strcmp(val, "0"))
				req->framing = CDN_CTL_FRAMING_OFF;
			else if (!strcmp(val, "toggle"))
				req->framing = CDN_CTL_FRAMING_TOGGLE;
			else {
				set_err(err, err_sz, "framing expects on, off, or toggle");
				return -EINVAL;
			}
		} else if (!strcmp(key, "zoom")) {
			float z = 0.0f;

			if (req->set_zoom) {
				set_err(err, err_sz, "duplicate 'zoom' control");
				return -EINVAL;
			}
			if (!strcmp(val, "auto")) {
				z = 0.0f;
			} else if (!parse_float_exact(val, &z) || z < 0.0f) {
				set_err(err, err_sz, "zoom expects 'auto' or a non-negative number");
				return -EINVAL;
			}
			req->set_zoom = true;
			req->zoom = z;
		} else if (!strcmp(key, "background")) {
			if (req->background != CDN_CTL_BG_KEEP) {
				set_err(err, err_sz, "duplicate 'background' control");
				return -EINVAL;
			}
			if (!strcmp(val, "off")) {
				req->background = CDN_CTL_BG_OFF;
			} else if (!strcmp(val, "blur")) {
				req->background = CDN_CTL_BG_BLUR;
			} else if (!strcmp(val, "replace")) {
				req->background = CDN_CTL_BG_REPLACE;
			} else if (!strncmp(val, "replace:", 8)) {
				const char *path = val + 8;
				size_t plen = strlen(path);

				if (plen == 0 || plen >= sizeof(req->bg_path)) {
					set_err(err, err_sz, "background=replace:<path> needs a non-empty path");
					return -EINVAL;
				}
				if (req->set_bg_path) {
					set_err(err, err_sz, "duplicate background path");
					return -EINVAL;
				}
				req->background = CDN_CTL_BG_REPLACE;
				req->set_bg_path = true;
				memcpy(req->bg_path, path, plen + 1);
			} else {
				set_err(err, err_sz, "background expects off, blur, or replace:<path>");
				return -EINVAL;
			}
		} else if (!strcmp(key, "background.path")) {
			if (req->set_bg_path) {
				set_err(err, err_sz, "duplicate 'background.path' control");
				return -EINVAL;
			}
			if (vlen >= sizeof(req->bg_path)) {
				set_err(err, err_sz, "background.path too long");
				return -EINVAL;
			}
			req->set_bg_path = true;
			memcpy(req->bg_path, val, vlen + 1);
		} else {
			set_err(err, err_sz, "unknown control key (use framing, zoom, background, background.path)");
			return -EINVAL;
		}

		if (!comma)
			break;
		p = comma + 1;
		if (!*p) {
			set_err(err, err_sz, "trailing comma in control command");
			return -EINVAL;
		}
	}

	return 0;
}

bool cdn_ctl_match_node(const char *own_prop, const char *node_name,
			const char *source_prop, const char *stream_name)
{
	char prefix[128];

	if (!own_prop || strcmp(own_prop, "output") != 0 || !node_name || !*node_name)
		return false;
	if (stream_name && *stream_name) {
		int n = snprintf(prefix, sizeof(prefix), "aurora_camera_denoise.%s.", stream_name);

		if (n <= 0 || (size_t)n >= sizeof(prefix))
			return false;
		return strncmp(node_name, prefix, (size_t)n) == 0;
	}
	/* Default stream nodes always publish aurora.camera-denoise.source. */
	return source_prop && *source_prop;
}

int cdn_ctl_parse_props(const struct spa_pod *param, struct cdn_ctl_state *st)
{
	const struct spa_pod_prop *prop;
	const struct spa_pod *p;
	const char *key = NULL;
	bool saw_any = false;

	if (!param || !st)
		return -EINVAL;
	prop = spa_pod_find_prop(param, NULL, SPA_PROP_params);
	if (!prop || !spa_pod_is_struct(&prop->value))
		return -EINVAL;

	SPA_POD_STRUCT_FOREACH(&prop->value, p) {
		if (!key) {
			if (spa_pod_get_string(p, &key))
				return -EINVAL;
			continue;
		}
		if (!strcmp(key, "camera.framing")) {
			bool v = false;

			if (spa_pod_get_bool(p, &v) == 0) {
				st->framing = v;
				saw_any = true;
			}
		} else if (!strcmp(key, "camera.zoom")) {
			float f = 0.0f;
			double d = 0.0;

			if (spa_pod_get_float(p, &f) == 0) {
				st->zoom = f;
				saw_any = true;
			} else if (spa_pod_get_double(p, &d) == 0) {
				st->zoom = (float)d;
				saw_any = true;
			}
		} else if (!strcmp(key, "camera.background")) {
			const char *s = NULL;

			if (spa_pod_get_string(p, &s) == 0 && s) {
				snprintf(st->background, sizeof(st->background), "%s", s);
				saw_any = true;
			}
		} else if (!strcmp(key, "camera.background.path")) {
			const char *s = NULL;

			if (spa_pod_get_string(p, &s) == 0 && s) {
				snprintf(st->bg_path, sizeof(st->bg_path), "%s", s);
				saw_any = true;
			}
		}
		key = NULL;
	}
	if (saw_any)
		st->have_props = true;
	return saw_any ? 0 : -ENOENT;
}

const struct spa_pod *cdn_ctl_build_props(const struct cdn_ctl_req *req,
					  const struct cdn_ctl_state *cur,
					  struct spa_pod_builder *b,
					  struct cdn_ctl_state *expected,
					  int *err_out, char *err, size_t err_sz)
{
	struct spa_pod_frame object, values;
	struct cdn_ctl_state exp;
	bool want_framing = false;
	bool send_framing = false;

	if (err_out)
		*err_out = 0;
	if (!req || !cur || !b || req->status_only) {
		if (err_out)
			*err_out = -EINVAL;
		set_err(err, err_sz, "invalid build_props arguments");
		return NULL;
	}

	exp = *cur;
	if (!exp.background[0])
		snprintf(exp.background, sizeof(exp.background), "off");

	if (req->framing != CDN_CTL_FRAMING_KEEP) {
		send_framing = true;
		if (req->framing == CDN_CTL_FRAMING_ON)
			want_framing = true;
		else if (req->framing == CDN_CTL_FRAMING_OFF)
			want_framing = false;
		else
			want_framing = !cur->framing;

		if (want_framing && !cur->framing_supported) {
			if (err_out)
				*err_out = -ENOTSUP;
			set_err(err, err_sz,
				"framing is not supported on this node (check apple,center-stage and aurora-camera-denoise-framing)");
			return NULL;
		}
		exp.framing = want_framing;
	}

	if (req->set_zoom) {
		if (!isfinite(req->zoom) ||
		    (req->zoom != 0.0f && (req->zoom < cur->zoom_min || req->zoom > cur->zoom_max))) {
			if (err_out)
				*err_out = -ERANGE;
			set_err(err, err_sz, "zoom out of supported range for this node");
			return NULL;
		}
		exp.zoom = req->zoom;
	}

	if (req->set_bg_path)
		snprintf(exp.bg_path, sizeof(exp.bg_path), "%s", req->bg_path);

	if (req->background != CDN_CTL_BG_KEEP) {
		if (req->background == CDN_CTL_BG_OFF) {
			snprintf(exp.background, sizeof(exp.background), "off");
		} else if (req->background == CDN_CTL_BG_BLUR) {
			snprintf(exp.background, sizeof(exp.background), "blur");
		} else {
			if (!exp.bg_path[0]) {
				if (err_out)
					*err_out = -EINVAL;
				set_err(err, err_sz, "background=replace requires an image path");
				return NULL;
			}
			snprintf(exp.background, sizeof(exp.background), "replace");
		}
	}

	spa_pod_builder_push_object(b, &object, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
	spa_pod_builder_prop(b, SPA_PROP_params, 0);
	spa_pod_builder_push_struct(b, &values);
	if (send_framing) {
		spa_pod_builder_string(b, "camera.framing");
		spa_pod_builder_bool(b, want_framing);
	}
	if (req->set_zoom) {
		spa_pod_builder_string(b, "camera.zoom");
		spa_pod_builder_float(b, req->zoom);
	}
	if (req->set_bg_path) {
		spa_pod_builder_string(b, "camera.background.path");
		spa_pod_builder_string(b, req->bg_path);
	}
	if (req->background != CDN_CTL_BG_KEEP) {
		spa_pod_builder_string(b, "camera.background");
		spa_pod_builder_string(b, exp.background);
	}
	spa_pod_builder_pop(b, &values);
	if (expected)
		*expected = exp;
	return spa_pod_builder_pop(b, &object);
}

bool cdn_ctl_state_matches(const struct cdn_ctl_req *req,
			   const struct cdn_ctl_state *expected,
			   const struct cdn_ctl_state *actual)
{
	if (!req || !expected || !actual || !actual->have_props)
		return false;
	if (req->framing != CDN_CTL_FRAMING_KEEP && actual->framing != expected->framing)
		return false;
	if (req->set_zoom && fabsf(actual->zoom - expected->zoom) > 1e-3f)
		return false;
	if (req->background != CDN_CTL_BG_KEEP && strcmp(actual->background, expected->background) != 0)
		return false;
	if (req->set_bg_path && strcmp(actual->bg_path, expected->bg_path) != 0)
		return false;
	return true;
}

/* ---------------------------------------------------------------------- */
/* PipeWire client round-trip                                              */

struct ctl_app;

struct ctl_node {
	struct ctl_app *app;
	uint32_t id;
	char name[256];
	char source_path[128];
	const char *stream_name;
	struct pw_proxy *proxy;
	struct spa_hook listener;
	struct cdn_ctl_state st;
	struct cdn_ctl_state expected;
	bool matched;
	bool applied;
	bool verified;
	bool failed;
};

struct ctl_app {
	struct pw_main_loop *loop;
	struct pw_context *context;
	struct pw_core *core;
	struct spa_hook core_listener;
	struct pw_registry *registry;
	struct spa_hook registry_listener;
	struct spa_source *timer;
	struct spa_source *verify_timer;

	struct cdn_ctl_req req;
	const char *stream_name;
	struct ctl_node nodes[CTL_MAX_NODES];
	int n_nodes;
	int phase; /* 0 = discovery, 1 = initial props, 2 = awaiting daemon apply */
	int sync_seq;
	int verify_steps;
	bool finished;
	bool timed_out;
	int exit_code;
};

static void print_node(const struct ctl_node *n)
{
	printf("node=%u name=%s source=%s framing.supported=%s framing=%s zoom=%.3f zoom.min=%.3f zoom.max=%.3f zoom.default=%.3f zoom.manual=%s background=%s",
	       n->id,
	       n->name[0] ? n->name : "-",
	       n->source_path[0] ? n->source_path : "-",
	       n->st.framing_supported ? "true" : "false",
	       n->st.framing ? "on" : "off",
	       n->st.zoom,
	       n->st.zoom_min,
	       n->st.zoom_max,
	       n->st.zoom_default,
	       n->st.zoom_manual ? "true" : "false",
	       n->st.background[0] ? n->st.background : "off");
	if (n->st.bg_path[0])
		printf(" background.path=%s", n->st.bg_path);
	putchar('\n');
}

static void on_node_info(void *data, const struct pw_node_info *info)
{
	struct ctl_node *n = data;
	const char *v, *own, *name, *src;

	if (!info || !info->props)
		return;
	own = spa_dict_lookup(info->props, OWN_PROP);
	name = spa_dict_lookup(info->props, PW_KEY_NODE_NAME);
	src = spa_dict_lookup(info->props, OWN_PROP ".source");
	if (name)
		snprintf(n->name, sizeof(n->name), "%s", name);
	n->matched = cdn_ctl_match_node(own, n->name, src, n->stream_name);
	if (!n->matched)
		return;
	v = spa_dict_lookup(info->props, OWN_PROP ".source-path");
	if (v)
		snprintf(n->source_path, sizeof(n->source_path), "%s", v);
	v = spa_dict_lookup(info->props, "camera.framing.supported");
	if (v)
		n->st.framing_supported = strcmp(v, "true") == 0;
	v = spa_dict_lookup(info->props, "camera.zoom.min");
	if (v)
		parse_float_exact(v, &n->st.zoom_min);
	v = spa_dict_lookup(info->props, "camera.zoom.max");
	if (v)
		parse_float_exact(v, &n->st.zoom_max);
	v = spa_dict_lookup(info->props, "camera.zoom.default");
	if (v)
		parse_float_exact(v, &n->st.zoom_default);
	v = spa_dict_lookup(info->props, "camera.zoom.manual");
	if (v)
		n->st.zoom_manual = strcmp(v, "true") == 0;
}

static void finish_apply(struct ctl_app *a)
{
	if (a->finished)
		return;
	a->finished = true;
	a->phase = 3;
	for (int i = 0; i < a->n_nodes; i++) {
		struct ctl_node *n = &a->nodes[i];

		if (!n->applied)
			continue;
		if (!cdn_ctl_state_matches(&a->req, &n->expected, &n->st)) {
			fprintf(stderr, "camera-denoise: %s: control transaction was rejected by daemon\n",
				n->name);
			a->exit_code = 1;
		}
		print_node(n);
	}
	pw_main_loop_quit(a->loop);
}

static bool all_applied_verified(const struct ctl_app *a)
{
	for (int i = 0; i < a->n_nodes; i++) {
		if (a->nodes[i].applied && !a->nodes[i].verified)
			return false;
	}
	return true;
}

static void on_node_param(void *data, int seq, uint32_t id, uint32_t index,
			  uint32_t next, const struct spa_pod *param)
{
	struct ctl_node *n = data;
	struct ctl_app *a = n->app;

	(void)seq;
	(void)index;
	(void)next;
	if (id != SPA_PARAM_Props || !param)
		return;
	if (cdn_ctl_parse_props(param, &n->st) != 0)
		return;
	if (a->phase == 2 && n->applied) {
		if (cdn_ctl_state_matches(&a->req, &n->expected, &n->st)) {
			n->verified = true;
			if (all_applied_verified(a))
				finish_apply(a);
		}
	}
}

static const struct pw_node_events node_events = {
	PW_VERSION_NODE_EVENTS,
	.info = on_node_info,
	.param = on_node_param,
};

static void on_registry_global(void *data, uint32_t id, uint32_t perms,
			       const char *type, uint32_t version,
			       const struct spa_dict *props)
{
	struct ctl_app *a = data;
	const char *name;
	struct ctl_node *n;

	(void)perms;
	(void)version;
	if (!type || strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props)
		return;
	/*
	 * Registry globals omit custom properties such as aurora.camera-denoise;
	 * pre-filter by node.name prefix and perform exact matching once the
	 * bound node delivers its full info.props.
	 */
	name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
	if (!name || strncmp(name, "aurora_camera_denoise.", 22) != 0 ||
	    strcmp(name, "aurora_camera_denoise.input") == 0)
		return;
	if (a->n_nodes >= CTL_MAX_NODES)
		return;

	n = &a->nodes[a->n_nodes++];
	memset(n, 0, sizeof(*n));
	n->app = a;
	n->id = id;
	n->stream_name = a->stream_name;
	n->st.zoom_min = 1.0f;
	n->st.zoom_max = 1.0f;
	n->st.zoom_default = 1.0f;
	snprintf(n->st.background, sizeof(n->st.background), "off");
	snprintf(n->name, sizeof(n->name), "%s", name);
	n->proxy = pw_registry_bind(a->registry, id, type, PW_VERSION_NODE, 0);
	if (n->proxy) {
		uint32_t sub_ids[] = { SPA_PARAM_Props };

		pw_node_add_listener((struct pw_node *)n->proxy, &n->listener, &node_events, n);
		pw_node_subscribe_params((struct pw_node *)n->proxy, sub_ids, 1);
		pw_node_enum_params((struct pw_node *)n->proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL);
	}
}

static const struct pw_registry_events registry_events = {
	PW_VERSION_REGISTRY_EVENTS,
	.global = on_registry_global,
};

static void on_core_done(void *data, uint32_t id, int seq)
{
	struct ctl_app *a = data;

	if (id != PW_ID_CORE || seq != a->sync_seq)
		return;

	if (a->phase == 0) {
		if (a->n_nodes == 0) {
			fprintf(stderr, "camera-denoise: no matching PipeWire output node found%s%s\n",
				a->stream_name ? " for --stream " : "",
				a->stream_name ? a->stream_name : "");
			a->exit_code = 1;
			pw_main_loop_quit(a->loop);
			return;
		}
		/* Wait one more sync for node info + Props enum replies. */
		a->phase = 1;
		a->sync_seq = pw_core_sync(a->core, PW_ID_CORE, 0);
		return;
	}

	if (a->phase == 1) {
		int matched_count = 0;

		for (int i = 0; i < a->n_nodes; i++)
			if (a->nodes[i].matched)
				matched_count++;
		if (matched_count == 0) {
			fprintf(stderr, "camera-denoise: no matching PipeWire output node found%s%s\n",
				a->stream_name ? " for --stream " : "",
				a->stream_name ? a->stream_name : "");
			a->exit_code = 1;
			pw_main_loop_quit(a->loop);
			return;
		}
		if (a->req.status_only) {
			for (int i = 0; i < a->n_nodes; i++)
				if (a->nodes[i].matched)
					print_node(&a->nodes[i]);
			a->exit_code = 0;
			pw_main_loop_quit(a->loop);
			return;
		}
		int any_sent = 0;
		for (int i = 0; i < a->n_nodes; i++) {
			struct ctl_node *n = &a->nodes[i];
			uint8_t buf[2048];
			struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
			int err_code = 0;
			char err_msg[256] = { 0 };
			const struct spa_pod *pod;

			if (!n->matched)
				continue;
			if (!n->proxy || !n->st.have_props) {
				fprintf(stderr, "camera-denoise: %s: node did not report current effect Props\n",
					n->name);
				n->failed = true;
				a->exit_code = 1;
				continue;
			}
			pod = cdn_ctl_build_props(&a->req, &n->st, &b, &n->expected,
						  &err_code, err_msg, sizeof(err_msg));
			if (!pod) {
				fprintf(stderr, "camera-denoise: %s: %s\n", n->name, err_msg);
				n->failed = true;
				a->exit_code = 1;
				continue;
			}
			pw_node_set_param((struct pw_node *)n->proxy, SPA_PARAM_Props, 0, pod);
			pw_node_enum_params((struct pw_node *)n->proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL);
			n->applied = true;
			n->verified = false;
			any_sent = 1;
		}
		if (!any_sent) {
			pw_main_loop_quit(a->loop);
			return;
		}
		a->phase = 2;
		a->verify_steps = 0;
		if (a->verify_timer) {
			struct timespec step = {
				.tv_sec = 0,
				.tv_nsec = CTL_VERIFY_STEP_MS * 1000000L,
			};
			pw_loop_update_timer(pw_main_loop_get_loop(a->loop),
					     a->verify_timer, &step, &step, false);
		}
		return;
	}
}

static void on_verify_tick(void *data, uint64_t expirations)
{
	struct ctl_app *a = data;

	(void)expirations;
	if (a->phase != 2)
		return;
	if (all_applied_verified(a)) {
		finish_apply(a);
		return;
	}
	a->verify_steps++;
	if (a->verify_steps >= CTL_VERIFY_MAX_STEPS) {
		finish_apply(a);
		return;
	}
	for (int i = 0; i < a->n_nodes; i++) {
		struct ctl_node *n = &a->nodes[i];

		if (n->applied && !n->verified && n->proxy)
			pw_node_enum_params((struct pw_node *)n->proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL);
	}
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
	struct ctl_app *a = data;

	(void)id;
	(void)seq;
	fprintf(stderr, "camera-denoise: PipeWire error (%d): %s\n", res, message ? message : "");
	a->exit_code = 1;
	pw_main_loop_quit(a->loop);
}

static const struct pw_core_events core_events = {
	PW_VERSION_CORE_EVENTS,
	.done = on_core_done,
	.error = on_core_error,
};

static void on_timeout(void *data, uint64_t expirations)
{
	struct ctl_app *a = data;

	(void)expirations;
	a->timed_out = true;
	a->exit_code = 1;
	fprintf(stderr, "camera-denoise: timed out waiting for PipeWire\n");
	pw_main_loop_quit(a->loop);
}

int cdn_ctl_run(const char *spec, const char *stream_name, int *argc, char ***argv)
{
	struct ctl_app a = { 0 };
	char err_msg[256] = { 0 };
	struct pw_loop *l;
	struct timespec ts = { .tv_sec = CTL_TIMEOUT_SEC, .tv_nsec = 0 };

	if (cdn_ctl_parse(spec, &a.req, err_msg, sizeof(err_msg)) < 0) {
		fprintf(stderr, "camera-denoise: --ctl: %s\n", err_msg);
		return 2;
	}
	a.stream_name = stream_name;

	pw_init(argc, argv);
	a.loop = pw_main_loop_new(NULL);
	if (!a.loop) {
		pw_deinit();
		return 1;
	}
	l = pw_main_loop_get_loop(a.loop);
	a.context = pw_context_new(l, NULL, 0);
	if (!a.context) {
		pw_main_loop_destroy(a.loop);
		pw_deinit();
		return 1;
	}
	a.core = pw_context_connect(a.context, NULL, 0);
	if (!a.core) {
		fprintf(stderr, "camera-denoise: cannot connect to PipeWire: %m\n");
		pw_context_destroy(a.context);
		pw_main_loop_destroy(a.loop);
		pw_deinit();
		return 1;
	}
	pw_core_add_listener(a.core, &a.core_listener, &core_events, &a);
	a.registry = pw_core_get_registry(a.core, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(a.registry, &a.registry_listener, &registry_events, &a);
	a.timer = pw_loop_add_timer(l, on_timeout, &a);
	if (a.timer)
		pw_loop_update_timer(l, a.timer, &ts, NULL, false);
	a.verify_timer = pw_loop_add_timer(l, on_verify_tick, &a);

	a.phase = 0;
	a.sync_seq = pw_core_sync(a.core, PW_ID_CORE, 0);
	pw_main_loop_run(a.loop);

	if (a.verify_timer)
		pw_loop_destroy_source(l, a.verify_timer);
	if (a.timer)
		pw_loop_destroy_source(l, a.timer);
	for (int i = 0; i < a.n_nodes; i++) {
		if (a.nodes[i].proxy) {
			spa_hook_remove(&a.nodes[i].listener);
			pw_proxy_destroy(a.nodes[i].proxy);
		}
	}
	spa_hook_remove(&a.registry_listener);
	pw_proxy_destroy((struct pw_proxy *)a.registry);
	spa_hook_remove(&a.core_listener);
	pw_core_disconnect(a.core);
	pw_context_destroy(a.context);
	pw_main_loop_destroy(a.loop);
	pw_deinit();
	return a.exit_code;
}
