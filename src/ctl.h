/* SPDX-License-Identifier: MIT */
#ifndef CDN_CTL_H
#define CDN_CTL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <spa/pod/builder.h>

#define CDN_CTL_PATH_MAX 512

enum cdn_ctl_framing_op {
	CDN_CTL_FRAMING_KEEP = 0,
	CDN_CTL_FRAMING_OFF,
	CDN_CTL_FRAMING_ON,
	CDN_CTL_FRAMING_TOGGLE,
};

enum cdn_ctl_bg_op {
	CDN_CTL_BG_KEEP = 0,
	CDN_CTL_BG_OFF,
	CDN_CTL_BG_BLUR,
	CDN_CTL_BG_REPLACE,
};

struct cdn_ctl_req {
	bool status_only;
	enum cdn_ctl_framing_op framing;
	bool set_zoom;
	float zoom; /* 0.0f = auto */
	enum cdn_ctl_bg_op background;
	bool set_bg_path;
	char bg_path[CDN_CTL_PATH_MAX];
};

struct cdn_ctl_state {
	bool framing_supported;
	float zoom_min;
	float zoom_max;
	float zoom_default;
	bool zoom_manual; /* a fixed zoom also works without framing */

	bool have_props;
	bool framing;
	float zoom;
	char background[16];
	char bg_path[CDN_CTL_PATH_MAX];
};

int cdn_ctl_parse(const char *spec, struct cdn_ctl_req *req, char *err, size_t err_sz);
bool cdn_ctl_match_node(const char *own_prop, const char *node_name,
			const char *source_prop, const char *stream_name);
int cdn_ctl_parse_props(const struct spa_pod *param, struct cdn_ctl_state *st);
const struct spa_pod *cdn_ctl_build_props(const struct cdn_ctl_req *req,
					  const struct cdn_ctl_state *cur,
					  struct spa_pod_builder *b,
					  struct cdn_ctl_state *expected,
					  int *err_out, char *err, size_t err_sz);
bool cdn_ctl_state_matches(const struct cdn_ctl_req *req,
			   const struct cdn_ctl_state *expected,
			   const struct cdn_ctl_state *actual);
int cdn_ctl_run(const char *spec, const char *stream_name, int *argc, char ***argv);

#endif /* CDN_CTL_H */
