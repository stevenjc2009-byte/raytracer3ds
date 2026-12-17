/*
 * host_render.c -- run the 3DS renderer on a PC and save the frame as a PPM.
 *
 * Builds source/render.c unchanged, so what you see here is what the 3DS
 * draws (the 3DS's float maths can differ in the last bit; nothing visible).
 *
 *   make -f Makefile.host
 *   ./host_render out.ppm                 default view
 *   ./host_render out.ppm YAW PITCH DIST  any orbit, angles in radians
 *   ./host_render out.ppm YAW PITCH DIST PASS   stop after PASS (0-4)
 */
#include "../source/render.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint8_t img[IMAGE_BYTES];

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s out.ppm [yaw pitch dist [last_pass]]\n", argv[0]);
		return 1;
	}

	render_init();

	Orbit orbit;
	orbit_default(&orbit);
	if (argc >= 5) {
		orbit.yaw = (float)atof(argv[2]);
		orbit.pitch = (float)atof(argv[3]);
		orbit.dist = (float)atof(argv[4]);
		orbit_clamp(&orbit);
	}
	const int last = (argc >= 6) ? atoi(argv[5]) : PASS_COUNT - 1;

	Camera cam;
	camera_from_orbit(&cam, &orbit);

	double total = 0.0;
	for (int pass = 0; pass <= last && pass < PASS_COUNT; pass++) {
		const double t0 = now();
		if (pass == PASS_AA)
			fprintf(stderr, "aa mask: %d px\n", render_build_aa_mask(img));
		for (int y = 0; y < SCREEN_H; y += BAND_ROWS)
			render_band(img, &cam, pass, y,
			            (y + BAND_ROWS < SCREEN_H) ? y + BAND_ROWS : SCREEN_H);
		const double dt = now() - t0;
		total += dt;
		fprintf(stderr, "pass %d (block %d): %.1f ms\n", pass, pass_block(pass), dt * 1e3);
	}
	fprintf(stderr, "total: %.1f ms\n", total * 1e3);

	FILE *f = fopen(argv[1], "wb");
	if (!f) {
		perror(argv[1]);
		return 1;
	}
	fprintf(f, "P6 %d %d 255\n", SCREEN_W, SCREEN_H);
	for (int y = 0; y < SCREEN_H; y++) {
		for (int x = 0; x < SCREEN_W; x++) {
			const uint8_t *p = img + 3 * (x * SCREEN_H + (SCREEN_H - 1 - y));
			fputc(p[2], f);
			fputc(p[1], f);
			fputc(p[0], f);
		}
	}
	fclose(f);
	return 0;
}
