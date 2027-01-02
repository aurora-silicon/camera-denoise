// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/config.h"

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : ".";
	char compat[512], boards[512], user[512], bad[512];
	struct cdn_config c;
	FILE *f;

	snprintf(compat, sizeof(compat), "%s/compat-test", dir);
	snprintf(boards, sizeof(boards), "%s/boards-test.conf", dir);
	snprintf(user, sizeof(user), "%s/user-test.conf", dir);
	snprintf(bad, sizeof(bad), "%s/bad-test.conf", dir);
	f = fopen(compat, "wb");
	fwrite("apple,j700\0apple,t8140\0apple,arm-platform\0", 1, 42, f);
	fclose(f);
	f = fopen(boards, "w");
	fputs("# test\n[apple,j616s]\nenter-gain = 3584\nexit-gain = 2816\n"
	      "[apple,j700]\nenter-gain = 2304  # Neo\nexit-gain = 1792\nramp-down-frames = 30\n", f);
	fclose(f);
	f = fopen(user, "w");
	fputs("[denoise]\nmode = on\nbackend = cpu\nexit-gain = 1500\ntemporal = off\nlow-light-frame-rate = off\n", f);
	fclose(f);
	f = fopen(bad, "w");
	fputs("[denoise]\nmode = sometimes\n", f);
	fclose(f);

	CHECK(cdn_config_load(&c, compat, boards, NULL, 0) == 0);
	CHECK(!strcmp(c.board, "apple,j700"));
	CHECK(c.trig.enter_gain == 2304 && c.trig.exit_gain == 1792);
	CHECK(!c.framing.supported);
	CHECK(c.mode == CDN_MODE_AUTO && !strcmp(c.backend, "auto"));
	CHECK(c.temporal);
	CHECK(c.low_light_frame_rate);
	/* auto tries the encoder's filter (kept only on its full hardware
	 * path); the GPU costs more energy than the CPU, so it is opt-in */
	CHECK(!strcmp(c.temporal_backend, "auto"));
	CHECK(!strcmp(cdn_temporal_backend(&c), "ave") && cdn_temporal_auto(&c));
	snprintf(c.temporal_backend, sizeof(c.temporal_backend), "gpu");
	CHECK(!strcmp(cdn_temporal_backend(&c), "gpu") && !cdn_temporal_auto(&c));
	snprintf(c.temporal_backend, sizeof(c.temporal_backend), "ave");
	CHECK(!strcmp(cdn_temporal_backend(&c), "ave") && !cdn_temporal_auto(&c));
	snprintf(c.temporal_backend, sizeof(c.temporal_backend), "cpu");
	CHECK(!strcmp(cdn_temporal_backend(&c), "cpu") && !cdn_temporal_auto(&c));
	snprintf(c.temporal_backend, sizeof(c.temporal_backend), "auto");
	snprintf(c.backend, sizeof(c.backend), "cpu");
	CHECK(!strcmp(cdn_temporal_backend(&c), "cpu") && !cdn_temporal_auto(&c));
	snprintf(c.temporal_backend, sizeof(c.temporal_backend), "gpu");
	CHECK(!strcmp(cdn_temporal_backend(&c), "cpu"));

	const char *s1[] = { "/nonexistent", user };
	CHECK(cdn_config_load(&c, compat, boards, s1, 2) == 0);
	CHECK(c.mode == CDN_MODE_ON && !strcmp(c.backend, "cpu"));
	CHECK(!c.temporal);
	CHECK(!c.low_light_frame_rate);
	CHECK(c.trig.enter_gain == 2304 && c.trig.exit_gain == 1500);

	/* Digital framing is a user opt-in, not a packaged board capability. */
	f = fopen(user, "a");
	fputs("framing-supported = true\nframing-zoom-min = 1\nframing-zoom-max = 6\nframing-zoom-default = 1.5\n", f);
	fclose(f);
	CHECK(cdn_config_load(&c, compat, boards, s1, 2) == 0);
	CHECK(c.framing.supported && c.framing.default_zoom == 1.5f);
	CHECK(cdn_config_load(&c, compat, boards, NULL, 0) == 0);
	CHECK(!c.framing.supported);
	f = fopen(user, "a"); fputs("framing-zoom-default = 7\n", f); fclose(f);
	CHECK(cdn_config_load(&c, compat, boards, s1, 2) != 0);

	f = fopen(user, "w");
	fputs("[denoise]\ntemporal-backend = gpu\n", f);
	fclose(f);
	CHECK(cdn_config_load(&c, compat, boards, s1, 2) == 0);
	CHECK(!strcmp(cdn_temporal_backend(&c), "gpu") && !strcmp(c.backend, "auto"));
	f = fopen(user, "w");
	fputs("[denoise]\ntemporal-backend = vulkan\n", f);
	fclose(f);
	CHECK(cdn_config_load(&c, compat, boards, s1, 2) != 0);

	const char *s2[] = { bad };
	CHECK(cdn_config_load(&c, compat, boards, s2, 1) != 0);

	/* unknown board: no thresholds, so only the temporal filter runs */
	CHECK(cdn_config_load(&c, "/nonexistent", boards, NULL, 0) == 0);
	CHECK(c.board[0] == 0 && c.trig.enter_gain == 0 && c.temporal);

    f = fopen(boards, "a");
    fputs("framing-supported = true\nframing-zoom-min = 1\nframing-zoom-max = 6\nframing-zoom-default = 1.5\n", f);
    fclose(f);
    CHECK(cdn_config_load(&c, compat, boards, NULL, 0) == 0);
    CHECK(c.framing.supported && c.framing.minimum == 1 && c.framing.maximum == 6 && c.framing.default_zoom == 1.5f);
    f = fopen(boards, "a"); fputs("framing-zoom-default = 7\n", f); fclose(f);
    CHECK(cdn_config_load(&c, compat, boards, NULL, 0) != 0);
	/* A user may opt in to framing on a board without framing data. */
	{
		char optin[512];
		snprintf(optin, sizeof(optin), "%s/framing-optin.conf", dir);
		f = fopen(optin, "w");
		fputs("[denoise]\nframing-supported = true\nframing-zoom-min = 1\nframing-zoom-max = 2\nframing-zoom-default = 1\n", f);
		fclose(f);
		f = fopen(boards, "w"); fputs("[apple,j700]\nenter-gain = 2304\n", f); fclose(f);
		const char *s3[] = { optin };
		CHECK(cdn_config_load(&c, compat, boards, NULL, 0) == 0 && !c.framing.supported);
		CHECK(cdn_config_load(&c, compat, boards, s3, 1) == 0);
		CHECK(c.framing.supported && c.framing.minimum == 1 && c.framing.maximum == 2 && c.framing.default_zoom == 1);
		f = fopen(optin, "a"); fputs("framing-zoom-max = 9\n", f); fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, s3, 1) != 0);
		remove(optin);
	}

	/* Sensor-keyed profiles: [sensor:<name>] takes priority over board
	 * compatible fallback, covers J614s/J616s/J614c/J616c via shipped
	 * boards.conf, and upgrades cleanly after deferred camera detection. */
	{
		const char *shipped = argc > 2 ? argv[2] : "../data/boards.conf";
		char sysfs[256], v0_dev[1024], v0_drv[1088], v0_sensor[1088];
		char v1_dev[1024], v1_drv[1088], v1_sensor[1088], tmp[1024];
		char compat_m4[512], sensor[64] = "";

		snprintf(compat_m4, sizeof(compat_m4), "%s/compat-j616c", dir);
		f = fopen(compat_m4, "wb");
		fwrite("apple,j616c\0apple,t6041\0apple,arm-platform\0", 1, 43, f);
		fclose(f);

		CHECK(cdn_config_load_sensor(&c, "imx958-uw", compat_m4, shipped, NULL, 0) == 0);
		CHECK(!strcmp(c.board, "sensor:imx958-uw"));
		CHECK(c.trig.enter_gain == 3584 && c.trig.exit_gain == 2816);
		CHECK(c.framing.supported && c.framing.minimum == 1.0f &&
		      c.framing.maximum == 3.0f && c.framing.default_zoom == 1.5f);

		/* User settings still override [sensor:imx958-uw] defaults. */
		f = fopen(user, "w");
		fputs("[denoise]\nexit-gain = 2400\nmode = on\n", f);
		fclose(f);
		const char *su[] = { user };
		CHECK(cdn_config_load_sensor(&c, "imx958-uw", compat_m4, shipped, su, 1) == 0);
		CHECK(!strcmp(c.board, "sensor:imx958-uw"));
		CHECK(c.mode == CDN_MODE_ON && c.trig.enter_gain == 3584 && c.trig.exit_gain == 2400);

		/* Sensor section wins over [<compatible>] fallback; unknown sensor falls back. */
		CHECK(cdn_config_load_sensor(&c, "imx958-uw", compat, shipped, NULL, 0) == 0);
		CHECK(!strcmp(c.board, "sensor:imx958-uw") && c.trig.enter_gain == 3584);
		CHECK(cdn_config_load_sensor(&c, "imx558", compat, shipped, NULL, 0) == 0);
		CHECK(!strcmp(c.board, "sensor:imx558") &&
		      c.trig.enter_gain == 2304 && c.trig.exit_gain == 1792 &&
		      c.trig.enter_noise == 7.0f && c.trig.exit_noise == 5.0f &&
		      !c.framing.supported);
		CHECK(cdn_config_load_sensor(&c, "imx248", compat, shipped, NULL, 0) == 0);
		CHECK(!strcmp(c.board, "apple,j700") && c.trig.enter_gain == 2304 && !c.framing.supported);

		/* IMX558 MacBook Pro boards (J504, J514s/c/m, J516s/c/m) resolve
		 * their compatible fallback before sensor detection and upgrade
		 * cleanly to [sensor:imx558]; unlisted IMX558 boards (e.g. J613)
		 * also match [sensor:imx558] once sysfs reports imx558. */
		{
			static const struct {
				const char *board;
				const char *soc;
			} imx558_mbp[] = {
				{ "apple,j504",  "apple,t8122" },
				{ "apple,j514s", "apple,t6030" },
				{ "apple,j514c", "apple,t6031" },
				{ "apple,j514m", "apple,t6034" },
				{ "apple,j516s", "apple,t6030" },
				{ "apple,j516c", "apple,t6031" },
				{ "apple,j516m", "apple,t6034" },
			};
			char compat_mbp[512];

			snprintf(compat_mbp, sizeof(compat_mbp), "%s/compat-imx558", dir);
			for (size_t i = 0; i < sizeof(imx558_mbp) / sizeof(imx558_mbp[0]); i++) {
				f = fopen(compat_mbp, "wb");
				fwrite(imx558_mbp[i].board, 1, strlen(imx558_mbp[i].board) + 1, f);
				fwrite(imx558_mbp[i].soc, 1, strlen(imx558_mbp[i].soc) + 1, f);
				fwrite("apple,arm-platform", 1, 19, f);
				fclose(f);

				CHECK(cdn_config_load_sensor(&c, NULL, compat_mbp, shipped, NULL, 0) == 0);
				CHECK(!strcmp(c.board, imx558_mbp[i].board));
				CHECK(c.trig.enter_gain == 2304 && c.trig.exit_gain == 1792 &&
				      c.trig.enter_noise == 7.0f && c.trig.exit_noise == 5.0f &&
				      c.trig.fps_threshold == 30.0f && c.trig.ramp_down_frames == 30 &&
				      !c.framing.supported);

				CHECK(cdn_config_load_sensor(&c, "imx558", compat_mbp, shipped, NULL, 0) == 0);
				CHECK(!strcmp(c.board, "sensor:imx558"));
				CHECK(c.trig.enter_gain == 2304 && c.trig.exit_gain == 1792 &&
				      c.trig.enter_noise == 7.0f && c.trig.exit_noise == 5.0f &&
				      !c.framing.supported);
			}

			f = fopen(compat_mbp, "wb");
			fwrite("apple,j613\0apple,t8122\0apple,arm-platform\0", 1, 42, f);
			fclose(f);
			CHECK(cdn_config_load_sensor(&c, "imx558", compat_mbp, shipped, NULL, 0) == 0);
			CHECK(!strcmp(c.board, "sensor:imx558") && c.trig.enter_gain == 2304 &&
			      c.trig.exit_gain == 1792 && !c.framing.supported);
			remove(compat_mbp);
		}

		/* Synthetic sysfs tree: deferred-start empty -> populated sensor, filtered by driver. */
		snprintf(sysfs, sizeof(sysfs), "%s/sysfs-test", dir);
		snprintf(v0_dev, sizeof(v0_dev), "%s/class/video4linux/video0/device", sysfs);
		snprintf(v0_drv, sizeof(v0_drv), "%s/driver", v0_dev);
		snprintf(v0_sensor, sizeof(v0_sensor), "%s/sensor", v0_dev);
		snprintf(v1_dev, sizeof(v1_dev), "%s/class/video4linux/video1/device", sysfs);
		snprintf(v1_drv, sizeof(v1_drv), "%s/driver", v1_dev);
		snprintf(v1_sensor, sizeof(v1_sensor), "%s/sensor", v1_dev);
		mkdir(sysfs, 0755);
		snprintf(tmp, sizeof(tmp), "%s/class", sysfs); mkdir(tmp, 0755);
		snprintf(tmp, sizeof(tmp), "%s/class/video4linux", sysfs); mkdir(tmp, 0755);
		snprintf(tmp, sizeof(tmp), "%s/class/video4linux/video0", sysfs); mkdir(tmp, 0755);
		mkdir(v0_dev, 0755);
		snprintf(tmp, sizeof(tmp), "%s/class/video4linux/video1", sysfs); mkdir(tmp, 0755);
		mkdir(v1_dev, 0755);
		remove(v0_drv); remove(v1_drv); remove(v0_sensor); remove(v1_sensor);
		CHECK(symlink("/sys/bus/platform/drivers/uvcvideo", v0_drv) == 0);
		CHECK(symlink("/sys/bus/platform/drivers/apple-isp", v1_drv) == 0);
		f = fopen(v0_sensor, "w"); fputs("other-sensor\n", f); fclose(f);

		/* video1 (apple-isp) has no sensor yet (deferred start); video0 (uvcvideo) is ignored. */
		CHECK(!cdn_v4l2_sensor("/dev/video1", sysfs, sensor, sizeof(sensor)));
		CHECK(!cdn_sysfs_find_sensor(sysfs, "apple-isp", sensor, sizeof(sensor)));
		CHECK(cdn_config_load_sensor(&c, sensor, compat, shipped, NULL, 0) == 0);
		CHECK(!strcmp(c.board, "apple,j700"));

		/* Stream start detects the camera and populates sysfs sensor. */
		f = fopen(v1_sensor, "w"); fputs("imx958-uw\n", f); fclose(f);
		CHECK(cdn_v4l2_sensor("/dev/video1", sysfs, sensor, sizeof(sensor)));
		CHECK(!strcmp(sensor, "imx958-uw"));
		sensor[0] = 0;
		CHECK(cdn_sysfs_find_sensor(sysfs, "apple-isp", sensor, sizeof(sensor)));
		CHECK(!strcmp(sensor, "imx958-uw"));
		CHECK(cdn_config_load_sensor(&c, sensor, compat, shipped, NULL, 0) == 0);
		CHECK(!strcmp(c.board, "sensor:imx958-uw") && c.framing.supported);

		/* Device-tree capability fallback: apple,center-stage on the ISP node
		 * selects [of:apple,center-stage] before first detection without a
		 * per-board section (e.g. J713, J715, J614s, J616c, J813). */
		{
			char v0_of[1088], v0_cs[1152], v1_of[1088], v1_cs[1152];
			char compat_j713[512];
			struct cdn_config sens;

			snprintf(v0_of, sizeof(v0_of), "%s/of_node", v0_dev);
			snprintf(v0_cs, sizeof(v0_cs), "%s/apple,center-stage", v0_of);
			snprintf(v1_of, sizeof(v1_of), "%s/of_node", v1_dev);
			snprintf(v1_cs, sizeof(v1_cs), "%s/apple,center-stage", v1_of);
			snprintf(compat_j713, sizeof(compat_j713), "%s/compat-j713", dir);
			f = fopen(compat_j713, "wb");
			fwrite("apple,j713\0apple,t8132\0apple,arm-platform\0", 1, 42, f);
			fclose(f);

			/* Invalid prop names and absent property return false. */
			CHECK(!cdn_sysfs_has_of_prop(sysfs, "apple-isp", NULL));
			CHECK(!cdn_sysfs_has_of_prop(sysfs, "apple-isp", ""));
			CHECK(!cdn_sysfs_has_of_prop(sysfs, "apple-isp", "../sensor"));
			CHECK(!cdn_sysfs_has_of_prop(sysfs, "apple-isp", "apple,center-stage"));

			/* Unlisted driver (uvcvideo) exposing the property is ignored. */
			mkdir(v0_of, 0755);
			f = fopen(v0_cs, "w"); fclose(f);
			CHECK(!cdn_sysfs_has_of_prop(sysfs, "apple-isp", "apple,center-stage"));

			/* Listed driver (apple-isp) exposing apple,center-stage matches. */
			mkdir(v1_of, 0755);
			f = fopen(v1_cs, "w"); fclose(f);
			CHECK(cdn_sysfs_has_of_prop(sysfs, "apple-isp", "apple,center-stage"));

			/* Without sensor or fallback, unlisted board has no board data. */
			CHECK(cdn_config_load_sensor(&c, NULL, compat_j713, shipped, NULL, 0) == 0);
			CHECK(c.board[0] == 0 && !c.framing.supported && c.trig.enter_gain == 0);

			/* With fallback, J713 gets the Center Stage profile matching imx958-uw. */
			CHECK(cdn_config_load_sensor(&sens, "imx958-uw", compat_j713, shipped, NULL, 0) == 0);
			CHECK(cdn_config_load_profile(&c, NULL, "of:apple,center-stage",
						      compat_j713, shipped, NULL, 0) == 0);
			CHECK(!strcmp(c.board, "of:apple,center-stage"));
			CHECK(c.trig.enter_gain == sens.trig.enter_gain &&
			      c.trig.exit_gain == sens.trig.exit_gain &&
			      c.trig.enter_noise == sens.trig.enter_noise &&
			      c.trig.exit_noise == sens.trig.exit_noise);
			CHECK(c.framing.supported &&
			      c.framing.minimum == sens.framing.minimum &&
			      c.framing.maximum == sens.framing.maximum &&
			      c.framing.default_zoom == sens.framing.default_zoom);

			/* User settings still override [of:apple,center-stage]. */
			CHECK(cdn_config_load_profile(&c, NULL, "of:apple,center-stage",
						      compat_j713, shipped, su, 1) == 0);
			CHECK(!strcmp(c.board, "of:apple,center-stage"));
			CHECK(c.mode == CDN_MODE_ON && c.trig.exit_gain == 2400);

			/* Explicit [<compatible>] and [sensor:<name>] both beat the fallback. */
			CHECK(cdn_config_load_profile(&c, NULL, "of:apple,center-stage",
						      compat, shipped, NULL, 0) == 0);
			CHECK(!strcmp(c.board, "apple,j700") && !c.framing.supported);
			CHECK(cdn_config_load_profile(&c, "imx958-uw", "of:apple,center-stage",
						      compat_j713, shipped, NULL, 0) == 0);
			CHECK(!strcmp(c.board, "sensor:imx958-uw") && c.framing.supported);

			remove(v0_cs); rmdir(v0_of);
			remove(v1_cs); rmdir(v1_of);
			remove(compat_j713);
		}

		remove(v0_sensor); remove(v1_sensor); remove(v0_drv); remove(v1_drv);
		rmdir(v0_dev); rmdir(v1_dev);
		snprintf(tmp, sizeof(tmp), "%s/class/video4linux/video0", sysfs); rmdir(tmp);
		snprintf(tmp, sizeof(tmp), "%s/class/video4linux/video1", sysfs); rmdir(tmp);
		snprintf(tmp, sizeof(tmp), "%s/class/video4linux", sysfs); rmdir(tmp);
		snprintf(tmp, sizeof(tmp), "%s/class", sysfs); rmdir(tmp);
		rmdir(sysfs);
		remove(compat_m4);
	}
	/* Non-finite / out-of-range numeric values and overlong lines */
	{
		char edge[512];
		const char *se[] = { edge };
		const char *bad_vals[] = {
			"enter-gain = -1\n",
			"enter-gain = nan\n",
			"enter-gain = inf\n",
			"enter-gain = 1e20\n",
			"exit-gain = -5\n",
			"exit-gain = nan\n",
			"enter-noise = nan\n",
			"enter-noise = 1e300\n",
			"exit-noise = inf\n",
			"exit-noise = -1e300\n",
			"fps-threshold = nan\n",
			"fps-threshold = -1\n",
			"fps-threshold = 1e300\n",
			"framing-zoom-max = 1e300\n",
			"framing-zoom-min = -1e300\n",
			"ramp-up-frames = -1\n",
			"ramp-up-frames = nan\n",
			"ramp-down-frames = 1e20\n",
			"threads = -2\n",
			"threads = nan\n",
			"threads = 1e20\n",
		};
		snprintf(edge, sizeof(edge), "%s/edge-test.conf", dir);
		for (size_t i = 0; i < sizeof(bad_vals) / sizeof(bad_vals[0]); i++) {
			f = fopen(edge, "w");
			fprintf(f, "[denoise]\n%s", bad_vals[i]);
			fclose(f);
			CHECK(cdn_config_load(&c, compat, boards, se, 1) != 0);
		}
		/* A comment longer than fgets's buffer must not split into a directive. */
		f = fopen(edge, "w");
		fputs("[denoise]\n# ", f);
		for (int i = 0; i < 600; i++) fputc('x', f);
		fputs("\nmode = off\n", f);
		fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, se, 1) == 0);
		CHECK(c.mode == CDN_MODE_OFF);

		f = fopen(edge, "w");
		fputs("[denoise]\n# ", f);
		for (int i = 0; i < 520; i++) fputc('x', f);
		fputs(" mode = off\n", f);
		fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, se, 1) == 0);
		CHECK(c.mode == CDN_MODE_AUTO);

		/* An overlong non-comment line is rejected rather than split. */
		f = fopen(edge, "w");
		fputs("[denoise]\nbackend = ", f);
		for (int i = 0; i < 520; i++) fputc('a', f);
		fputs("\n", f);
		fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, se, 1) != 0);

		/* Section header syntax: reject trailing garbage, empty, and >=128-byte names; allow comments. */
		f = fopen(edge, "w");
		fputs("[denoise] garbage\nmode = off\n", f);
		fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, se, 1) != 0);

		f = fopen(edge, "w");
		fputs("[]\nmode = off\n", f);
		fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, se, 1) != 0);

		f = fopen(edge, "w");
		fputc('[', f);
		for (int i = 0; i < 140; i++) fputc('a', f);
		fputs("]\nmode = off\n", f);
		fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, se, 1) != 0);

		f = fopen(edge, "w");
		fputs("[denoise] # inline comment\nmode = off\n", f);
		fclose(f);
		CHECK(cdn_config_load(&c, compat, boards, se, 1) == 0 && c.mode == CDN_MODE_OFF);

		/* NULL boards_path or NULL settings array must not segfault. */
		CHECK(cdn_config_load_profile(&c, "imx958-uw", "of:apple,center-stage",
					      compat, NULL, NULL, 0) == 0);
		CHECK(c.board[0] == 0);
		CHECK(cdn_config_load(&c, compat, NULL, NULL, 1) == 0);
		CHECK(cdn_config_load_profile(NULL, NULL, NULL, compat, boards, NULL, 0) != 0);
		remove(edge);
	}
	remove(compat); remove(boards); remove(user); remove(bad);
	printf(fails ? "FAIL\n" : "PASS\n");
	return fails != 0;
}
