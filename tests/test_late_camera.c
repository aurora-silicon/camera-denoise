// SPDX-License-Identifier: MIT
/*
 * The camera driver may load after the daemon has started. Run the daemon's
 * own code for an appearing camera on a synthetic sysfs tree, without a
 * PipeWire server or a camera.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <pipewire/pipewire.h>

#include "../src/config.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static char sysfs[512];
static int binds;
static char zoom_max[16];

static bool test_find_sensor(const char *root, const char *drivers, char *sensor, size_t size)
{
	(void)root;
	return cdn_sysfs_find_sensor(sysfs, drivers, sensor, size);
}

static bool test_has_of_prop(const char *root, const char *drivers, const char *prop)
{
	(void)root;
	return cdn_sysfs_has_of_prop(sysfs, drivers, prop);
}

/* Counts the cameras the daemon wants; without a proxy it drops them again. */
static void *test_bind(void)
{
	binds++;
	return NULL;
}

/* What the daemon publishes on the node of a camera that is already there. */
static int test_update_properties(struct pw_stream *stream, const struct spa_dict *dict)
{
	const char *zoom = spa_dict_lookup(dict, "camera.zoom.max");

	(void)stream;
	snprintf(zoom_max, sizeof(zoom_max), "%s", zoom ? zoom : "");
	return 0;
}

static int test_update_params(struct pw_stream *stream, const struct spa_pod **params, uint32_t n)
{
	(void)stream; (void)params; (void)n;
	return 0;
}

#undef pw_registry_bind
#define pw_registry_bind(...) test_bind()
#define pw_stream_update_properties test_update_properties
#define pw_stream_update_params test_update_params
#define cdn_sysfs_find_sensor test_find_sensor
#define cdn_sysfs_has_of_prop test_has_of_prop
#define main daemon_main
#include "../src/main.c"
#undef main

static const char *const dirs[] = {
	"", "/class", "/class/video4linux", "/class/video4linux/video0",
	"/class/video4linux/video0/device", "/class/video4linux/video0/device/of_node",
};
#define NDIRS (sizeof(dirs) / sizeof(dirs[0]))
#define DEVICE "/class/video4linux/video0/device"

static void write_file(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");

	CHECK(f != NULL);
	if (!f)
		return;
	fputs(text, f);
	fclose(f);
}

/* An apple-isp camera; before its first use the kernel gives no sensor name. */
static void driver_loads(const char *sensor)
{
	char path[1024];

	for (size_t i = 0; i < NDIRS; i++) {
		snprintf(path, sizeof(path), "%s%s", sysfs, dirs[i]);
		mkdir(path, 0755);
	}
	snprintf(path, sizeof(path), "%s" DEVICE "/driver", sysfs);
	CHECK(symlink("/sys/bus/platform/drivers/apple-isp", path) == 0);
	snprintf(path, sizeof(path), "%s" DEVICE "/of_node/apple,center-stage", sysfs);
	write_file(path, "");
	if (sensor) {
		snprintf(path, sizeof(path), "%s" DEVICE "/sensor", sysfs);
		write_file(path, sensor);
	}
}

static void driver_unloads(void)
{
	static const char *const files[] = { "/driver", "/of_node/apple,center-stage", "/sensor" };
	char path[1024];

	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		snprintf(path, sizeof(path), "%s" DEVICE "%s", sysfs, files[i]);
		remove(path);
	}
	for (size_t i = NDIRS; i-- > 0;) {
		snprintf(path, sizeof(path), "%s%s", sysfs, dirs[i]);
		rmdir(path);
	}
}

static void daemon_starts(struct app *a, const char *boards, const char *settings)
{
	memset(a, 0, sizeof(*a));
	a->boards_path = boards;
	a->cli_config = settings;
	spa_list_init(&a->cams);
	CHECK(load_config(a) == 0);
}

static void source_appears(struct app *a, uint32_t id)
{
	const struct spa_dict_item item = SPA_DICT_ITEM_INIT(PW_KEY_MEDIA_CLASS, "Video/Source");
	const struct spa_dict props = SPA_DICT_INIT(&item, 1);

	on_global(a, id, 0, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &props);
}

/* A webcam that the user lists in "drivers" is there first. It shares the config. */
static void webcam_first(const char *boards, const char *settings, const char *sensor)
{
	struct app a;
	struct cam webcam = { .app = &a };

	daemon_starts(&a, boards, settings);
	webcam.out = (struct pw_stream *)&webcam; /* only the two fakes above get it */
	spa_list_append(&a.cams, &webcam.link);
	zoom_max[0] = 0;
	driver_loads(sensor);
	source_appears(&a, 2);
	CHECK(!strcmp(zoom_max, "3.000"));
	CHECK(webcam.trig.cfg.enter_gain == a.cfg.trig.enter_gain && a.cfg.trig.enter_gain > 0);
	driver_unloads();
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	char boards[512], settings[512];
	struct app a;

	snprintf(sysfs, sizeof(sysfs), "%s/late-camera-sysfs", dir);
	snprintf(boards, sizeof(boards), "%s/late-camera-boards.conf", dir);
	snprintf(settings, sizeof(settings), "%s/late-camera-settings.conf", dir);
	driver_unloads();
	CHECK(!setenv("CDN_BACKEND_DIR", sysfs, 1)); /* never an installed plugin */
	/* No [<compatible>] section, so the machine that runs the test does not matter. */
	write_file(boards,
		   "[of:apple,center-stage]\nenter-gain = 3584\nexit-gain = 2816\n"
		   "framing-supported = true\nframing-zoom-max = 3\n"
		   "[sensor:test-sensor]\nenter-gain = 1000\nframing-zoom-max = 3\n");
	write_file(settings, "[denoise]\nexit-gain = 2400\n");

	/* The daemon starts first. A camera of another driver changes nothing. */
	daemon_starts(&a, boards, settings);
	CHECK(!a.cfg.board[0] && !a.cfg.framing.supported && a.cfg.trig.enter_gain == 0);
	source_appears(&a, 1);
	CHECK(!a.cfg.board[0] && !a.cfg.framing.supported);

	/* The built-in camera brings its profile; the user's settings still win. */
	driver_loads(NULL);
	source_appears(&a, 2);
	CHECK(!strcmp(a.cfg.board, "of:apple,center-stage"));
	CHECK(a.cfg.framing.supported && a.cfg.framing.maximum == 3);
	CHECK(a.cfg.trig.enter_gain == 3584 && a.cfg.trig.exit_gain == 2400);

	/* A loaded profile is not loaded again for the next camera. */
	a.cfg.trig.enter_gain = 1234;
	source_appears(&a, 3);
	CHECK(a.cfg.trig.enter_gain == 1234);
	driver_unloads();

	/* A driver that knows its sensor from the start. */
	daemon_starts(&a, boards, settings);
	driver_loads("test-sensor\n");
	source_appears(&a, 1);
	CHECK(!strcmp(a.cfg.board, "sensor:test-sensor") && !strcmp(a.sensor, "test-sensor"));
	driver_unloads();

	webcam_first(boards, settings, NULL);
	webcam_first(boards, settings, "test-sensor\n");

	/* With temporal = off a camera without levels is left alone: look first. */
	write_file(settings, "[denoise]\ntemporal = off\n");
	daemon_starts(&a, boards, settings);
	driver_loads(NULL);
	binds = 0;
	source_appears(&a, 1);
	CHECK(binds == 1);
	driver_unloads();

	remove(boards);
	remove(settings);
	printf(fails ? "FAIL\n" : "PASS\n");
	return fails != 0;
}
