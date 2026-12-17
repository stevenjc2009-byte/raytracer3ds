/*
 * render.h -- the ray tracer itself, with no dependency on libctru.
 *
 * Everything here is plain C99 + libm so the same file builds on a PC (see
 * tools/host_render.c and Makefile.host) and can be checked there before it
 * ever goes near a 3DS.
 *
 * The image is written in the top screen's native layout: GSP_BGR8_OES,
 * 3 bytes per pixel, column-major, origin at the bottom-left. So the 3DS side
 * can memcpy it straight into the framebuffer.
 */
#ifndef RENDER_H
#define RENDER_H

#include <stdint.h>

#define SCREEN_W 400 /* top screen, displayed width  */
#define SCREEN_H 240 /* top screen, displayed height */
#define IMAGE_BYTES (SCREEN_W * SCREEN_H * 3)

/*
 * Progressive refinement. A frame is built in passes, each one sharper:
 *
 *   pass 0  one ray per 8x8 block   (1/64 of the rays -- the "moving" preview)
 *   pass 1  one ray per 4x4 block
 *   pass 2  one ray per 2x2 block
 *   pass 3  one ray per pixel
 *   pass 4  extra rays on edge pixels only (adaptive anti-aliasing)
 *
 * Any camera movement restarts at pass 0, so the view always answers the
 * Circle Pad straight away and sharpens once you let go.
 */
#define PASS_COUNT 5
#define PASS_AA 4
#define BAND_ROWS 16 /* rows rendered per work unit; a multiple of the 8px block */

typedef struct {
	float x, y, z;
} Vec3;

/* Orbit camera: always looks at `target` from a point on a sphere around it. */
typedef struct {
	float yaw;   /* radians, around +Y; 0 looks down -Z            */
	float pitch; /* radians above the horizon                       */
	float dist;  /* distance from the target                        */
	Vec3 target;
} Orbit;

typedef struct {
	Vec3 origin;
	Vec3 right;
	Vec3 up;
	Vec3 forward;
	float tan_half_fov;
	float aspect;
} Camera;

#define ORBIT_PITCH_MIN 0.05f
#define ORBIT_PITCH_MAX 1.45f
#define ORBIT_DIST_MIN 2.2f
#define ORBIT_DIST_MAX 9.0f

/* Builds the gamma table. Call once before rendering. */
void render_init(void);

void orbit_default(Orbit *o);
void orbit_clamp(Orbit *o);
void camera_from_orbit(Camera *cam, const Orbit *o);

/* Block size (in pixels) for a pass; 1 for both the per-pixel and AA passes. */
int pass_block(int pass);

/*
 * Render the share of band [y0, y1) that belongs to one core: the columns of
 * blocks starting at x_start and every x_step pixels after it, each one
 * pass_block(pass) pixels wide.
 *
 * Two cores split a band by column, one block apart, stepping two blocks.
 * Columns rather than rows because the image is column-major: two cores
 * writing alternate rows would share every cache line, and fight over them.
 */
void render_rows(uint8_t *img, const Camera *cam, int pass,
                 int y0, int y1, int x_start, int x_step);

/* Render a whole band [y0, y1) on one core. */
void render_band(uint8_t *img, const Camera *cam, int pass, int y0, int y1);

/*
 * Must run once between pass 3 and pass 4, on one core: marks the pixels
 * whose colour differs sharply from a neighbour. Only those get extra rays.
 * Returns how many pixels were marked.
 */
int render_build_aa_mask(const uint8_t *img);

#endif
