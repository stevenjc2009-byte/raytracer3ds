/*
 * render.c -- Whitted-style ray tracer: boxes, spheres and a checkerboard
 * floor, one directional light, hard shadows, recursive reflections.
 *
 * Pipeline per ray:
 *   nearest hit (ray/box slab test, ray/sphere, ray/plane)
 *   -> Phong shading (ambient + Lambert + specular), gated by a shadow ray
 *   -> reflection ray, recursing while the reflection can still be seen
 *   -> gamma via a lookup table, packed to BGR8
 *
 * No libctru in here -- see render.h.
 */
#include "render.h"

#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------------------------------ CONFIG */

#define MAX_DEPTH 3   /* reflection bounces after the primary ray          */
#define MIN_WEIGHT 0.03f /* stop reflecting once a bounce adds < 3% of a pixel */
#define RAY_EPS 1e-3f /* surface offset to stop self-intersection acne     */
#define FAR_T 1e30f   /* "no hit" distance                                 */

#define FOV_DEG 55.0f    /* vertical field of view                         */
#define FADE_START 18.0f /* floor starts blending into the sky here...     */
#define FADE_END 55.0f   /* ...and is fully sky here (kills checker moire) */

/* Adaptive AA: a pixel gets 4 extra rays if any channel differs from its
 * right or lower neighbour by more than this (0-255 scale). */
#define AA_THRESHOLD 14

/* ------------------------------------------------------------------ VECTORS */

static inline Vec3 v3(float x, float y, float z)
{
	Vec3 v = { x, y, z };
	return v;
}

static inline Vec3 v_add(Vec3 a, Vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline Vec3 v_sub(Vec3 a, Vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline Vec3 v_scale(Vec3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline Vec3 v_mul(Vec3 a, Vec3 b) { return v3(a.x * b.x, a.y * b.y, a.z * b.z); }
static inline float v_dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

static inline Vec3 v_cross(Vec3 a, Vec3 b)
{
	return v3(a.y * b.z - a.z * b.y,
	          a.z * b.x - a.x * b.z,
	          a.x * b.y - a.y * b.x);
}

static inline Vec3 v_norm(Vec3 a)
{
	const float len2 = v_dot(a, a);
	return (len2 > 0.0f) ? v_scale(a, 1.0f / sqrtf(len2)) : a;
}

/* Mirror `incident` about unit normal `n`. */
static inline Vec3 v_reflect(Vec3 incident, Vec3 n)
{
	return v_sub(incident, v_scale(n, 2.0f * v_dot(incident, n)));
}

static inline Vec3 v_lerp(Vec3 a, Vec3 b, float t)
{
	return v_add(a, v_scale(v_sub(b, a), t));
}

static inline float clampf(float v, float lo, float hi)
{
	return (v < lo) ? lo : (v > hi) ? hi : v;
}

/* ---------------------------------------------------------------- MATERIALS */

typedef struct {
	int checker;         /* 1: alternate col_a / col_b in a grid     */
	float checker_scale; /* cells per world unit                     */
	Vec3 col_a;          /* diffuse colour (light square if checker) */
	Vec3 col_b;          /* dark square                              */
	Vec3 refl_tint;      /* colour multiplier on reflected light     */
	float reflectivity;  /* head-on if fresnel, else constant        */
	int fresnel;         /* 1: Schlick -- reflects more at grazing   */
	float shininess;
	float spec;
} Material;

/* Gold cube. Reflectivity used to be 0.82, which let the mirror image of the
 * floor swamp the cube's own colour so it read as glass; at 0.30 its own
 * checker leads and the reflection reads as polish. */
static const Material MAT_GOLD = {
	1, 4.0f,
	{ 0.95f, 0.70f, 0.30f }, { 0.62f, 0.38f, 0.13f },
	{ 1.00f, 0.80f, 0.45f }, 0.30f, 0,
	160.0f, 1.10f,
};

static const Material MAT_CHROME = {
	0, 1.0f,
	{ 0.30f, 0.30f, 0.32f }, { 0, 0, 0 },
	{ 0.95f, 0.96f, 1.00f }, 0.85f, 0,
	300.0f, 1.40f,
};

/* Glossy plastic: mostly its own colour, with a Fresnel sheen at the rim. */
static const Material MAT_RED = {
	0, 1.0f,
	{ 0.80f, 0.10f, 0.08f }, { 0, 0, 0 },
	{ 1.00f, 1.00f, 1.00f }, 0.06f, 1,
	80.0f, 0.70f,
};

static const Material MAT_BLUE = {
	0, 1.0f,
	{ 0.10f, 0.25f, 0.85f }, { 0, 0, 0 },
	{ 1.00f, 1.00f, 1.00f }, 0.06f, 1,
	80.0f, 0.70f,
};

static const Material MAT_JADE = {
	0, 1.0f,
	{ 0.12f, 0.55f, 0.40f }, { 0, 0, 0 },
	{ 0.80f, 1.00f, 0.90f }, 0.15f, 1,
	60.0f, 0.45f,
};

/* Polished floor: Fresnel-weighted, so it mirrors far more at grazing angles.
 * Head-on reflectivity was 0.28; the reflected sky is not shadowed, so it
 * washed the shadows out to pale grey. 0.10 keeps them readable. */
static const Material MAT_FLOOR = {
	1, 1.0f,
	{ 0.88f, 0.88f, 0.90f }, { 0.06f, 0.07f, 0.09f },
	{ 0.92f, 0.94f, 1.00f }, 0.10f, 1,
	90.0f, 0.55f,
};

/* -------------------------------------------------------------------- SCENE */

#define PLANE_Y 0.0f /* infinite floor, normal +Y */

typedef enum { OBJ_BOX, OBJ_SPHERE } ObjKind;

typedef struct {
	ObjKind kind;
	Vec3 a;      /* box: min corner     sphere: centre         */
	Vec3 b;      /* box: max corner     sphere: (radius, 0, 0) */
	const Material *mat;
} Object;

/* Everything rests on the floor, so each object's base meets y = 0. */
static const Object SCENE[] = {
	{ OBJ_BOX, { -0.50f, 0.00f, -0.50f }, { 0.50f, 1.00f, 0.50f }, &MAT_GOLD },
	{ OBJ_SPHERE, { -1.45f, 0.55f, 0.35f }, { 0.55f, 0, 0 }, &MAT_CHROME },
	{ OBJ_SPHERE, { 1.10f, 0.38f, 1.00f }, { 0.38f, 0, 0 }, &MAT_RED },
	{ OBJ_SPHERE, { 1.30f, 0.26f, -1.00f }, { 0.26f, 0, 0 }, &MAT_BLUE },
	{ OBJ_BOX, { -0.95f, 0.00f, 1.15f }, { -0.25f, 0.28f, 1.85f }, &MAT_JADE },
};
#define SCENE_COUNT ((int)(sizeof(SCENE) / sizeof(SCENE[0])))

/* Bounding sphere around every object, built in render_init(). Most rays
 * (sky, distant floor) miss it, and then skip all the object tests. */
static Vec3 bound_c;
static float bound_r2;

/* Directional light: LIGHT_DIR points *towards* the light. Lower than it was
 * (elevation ~35 degrees), so shadows are long enough to see. The default
 * camera sits off to the light's side; the old one sat almost in line with
 * the light, so every shadow fell straight behind its object. */
static Vec3 LIGHT_DIR; /* normalised in render_init() */
static const Vec3 LIGHT_DIR_RAW = { 0.45f, 0.58f, 0.68f };
static const Vec3 LIGHT_COLOR = { 1.00f, 0.96f, 0.88f };
static const Vec3 AMBIENT = { 0.14f, 0.16f, 0.21f };

/* ------------------------------------------------------------ INTERSECTIONS */

typedef struct {
	float t;
	Vec3 p;      /* hit position                                 */
	Vec3 n;      /* unit surface normal, facing the incoming ray */
	const Material *mat;
	int is_floor;
} Hit;

/*
 * Ray/AABB via the slab method. Records which slab produced the entry point,
 * so the face normal falls straight out of the test.
 */
static int hit_box(Vec3 ro, Vec3 rd, Vec3 bmin_v, Vec3 bmax_v,
                   float t_min, float t_max, float *t_out, Vec3 *n_out)
{
	const float o[3] = { ro.x, ro.y, ro.z };
	const float d[3] = { rd.x, rd.y, rd.z };
	const float bmin[3] = { bmin_v.x, bmin_v.y, bmin_v.z };
	const float bmax[3] = { bmax_v.x, bmax_v.y, bmax_v.z };

	float t_near = -FAR_T;
	float t_far = FAR_T;
	int axis = -1;
	float sign = -1.0f;

	for (int a = 0; a < 3; a++) {
		if (fabsf(d[a]) < 1e-8f) {
			if (o[a] < bmin[a] || o[a] > bmax[a])
				return 0;
			continue;
		}

		const float inv = 1.0f / d[a];
		float t0 = (bmin[a] - o[a]) * inv;
		float t1 = (bmax[a] - o[a]) * inv;
		float face = -1.0f; /* entered through the min face */

		if (t0 > t1) {
			const float tmp = t0;
			t0 = t1;
			t1 = tmp;
			face = 1.0f; /* entered through the max face */
		}

		if (t0 > t_near) {
			t_near = t0;
			axis = a;
			sign = face;
		}
		if (t1 < t_far)
			t_far = t1;

		if (t_near > t_far)
			return 0;
	}

	if (axis < 0 || t_near < t_min || t_near > t_max)
		return 0;

	*t_out = t_near;
	*n_out = v3(axis == 0 ? sign : 0.0f,
	            axis == 1 ? sign : 0.0f,
	            axis == 2 ? sign : 0.0f);
	return 1;
}

/* Ray/sphere, nearest root in range. rd is unit length, so a == 1. */
static int hit_sphere(Vec3 ro, Vec3 rd, Vec3 c, float r,
                      float t_min, float t_max, float *t_out)
{
	const Vec3 oc = v_sub(ro, c);
	const float b = v_dot(oc, rd);
	const float cc = v_dot(oc, oc) - r * r;
	const float disc = b * b - cc;

	if (disc < 0.0f)
		return 0;

	const float s = sqrtf(disc);
	float t = -b - s;
	if (t < t_min)
		t = -b + s;
	if (t < t_min || t > t_max)
		return 0;

	*t_out = t;
	return 1;
}

/* Does the ray pass through the scene's bounding sphere at all? */
static inline int hits_bound(Vec3 ro, Vec3 rd)
{
	const Vec3 oc = v_sub(ro, bound_c);
	const float b = v_dot(oc, rd);
	const float cc = v_dot(oc, oc) - bound_r2;

	if (cc > 0.0f && b > 0.0f)
		return 0; /* outside and pointing away */
	return b * b - cc >= 0.0f;
}

/* Test one object; on a nearer hit, fill t/n. */
static int hit_object(const Object *o, Vec3 ro, Vec3 rd,
                      float t_min, float t_max, float *t, Vec3 *n)
{
	if (o->kind == OBJ_BOX)
		return hit_box(ro, rd, o->a, o->b, t_min, t_max, t, n);

	if (!hit_sphere(ro, rd, o->a, o->b.x, t_min, t_max, t))
		return 0;

	const Vec3 p = v_add(ro, v_scale(rd, *t));
	*n = v_scale(v_sub(p, o->a), 1.0f / o->b.x);
	if (v_dot(*n, rd) > 0.0f)
		*n = v_scale(*n, -1.0f);
	return 1;
}

/* Nearest-hit query over the whole scene. */
static int scene_intersect(Vec3 ro, Vec3 rd, float t_min, float t_max, Hit *h)
{
	int found = 0;
	float best = t_max;
	float t;
	Vec3 n;

	if (hits_bound(ro, rd)) {
		for (int i = 0; i < SCENE_COUNT; i++) {
			if (hit_object(&SCENE[i], ro, rd, t_min, best, &t, &n)) {
				best = t;
				found = 1;
				h->t = t;
				h->n = n;
				h->mat = SCENE[i].mat;
				h->is_floor = 0;
			}
		}
	}

	/* Floor: only a downward ray can reach it from above. */
	if (rd.y < -1e-8f) {
		t = (PLANE_Y - ro.y) / rd.y;
		if (t >= t_min && t <= best) {
			best = t;
			found = 1;
			h->t = t;
			h->n = v3(0.0f, 1.0f, 0.0f);
			h->mat = &MAT_FLOOR;
			h->is_floor = 1;
		}
	}

	if (found)
		h->p = v_add(ro, v_scale(rd, h->t));
	return found;
}

/*
 * Shadow ray: any object hit occludes. The floor is never tested -- the light
 * is above it and every surface point is at or above it, so it cannot sit
 * between them.
 */
static int scene_occluded(Vec3 ro, Vec3 rd)
{
	float t;
	Vec3 n;

	if (!hits_bound(ro, rd))
		return 0;

	for (int i = 0; i < SCENE_COUNT; i++) {
		if (hit_object(&SCENE[i], ro, rd, RAY_EPS, FAR_T, &t, &n))
			return 1;
	}
	return 0;
}

/* ------------------------------------------------------------ SKY / SHADING */

static Vec3 sky_color(Vec3 rd)
{
	const Vec3 horizon = v3(0.78f, 0.85f, 0.95f);
	const Vec3 zenith = v3(0.16f, 0.34f, 0.74f);

	const float t = clampf(0.5f * (rd.y + 1.0f), 0.0f, 1.0f);
	Vec3 c = v_lerp(horizon, zenith, t);

	/* Sun disc and glow -- what the mirrors catch. */
	const float sun = v_dot(rd, LIGHT_DIR);
	if (sun > 0.8f) { /* below this the glow is < 0.2% */
		const float disc = powf(sun, 1200.0f) * 9.0f;
		const float glow = powf(sun, 24.0f) * 0.35f;
		c = v_add(c, v_scale(LIGHT_COLOR, disc + glow));
	}

	return c;
}

static Vec3 albedo_at(const Hit *h)
{
	const Material *m = h->mat;
	if (!m->checker)
		return m->col_a;

	/* Use the two axes that are not the normal, so the checker stays square
	 * on every face. */
	float u, v;
	if (fabsf(h->n.x) > 0.5f) {
		u = h->p.z;
		v = h->p.y;
	} else if (fabsf(h->n.y) > 0.5f) {
		u = h->p.x;
		v = h->p.z;
	} else {
		u = h->p.x;
		v = h->p.y;
	}

	const int cell = (int)floorf(u * m->checker_scale) +
	                 (int)floorf(v * m->checker_scale);
	return ((cell & 1) == 0) ? m->col_a : m->col_b;
}

/* Ambient + Lambert + Phong, with diffuse and specular killed by a shadow ray. */
static Vec3 shade_direct(const Hit *h, Vec3 albedo, Vec3 rd)
{
	Vec3 color = v_mul(AMBIENT, albedo);

	const float n_dot_l = v_dot(h->n, LIGHT_DIR);
	if (n_dot_l <= 0.0f)
		return color;

	if (scene_occluded(v_add(h->p, v_scale(h->n, RAY_EPS)), LIGHT_DIR))
		return color;

	color = v_add(color, v_scale(v_mul(albedo, LIGHT_COLOR), n_dot_l));

	/* Phong: the light's mirror direction against the view direction. */
	const Vec3 light_refl = v_reflect(v_scale(LIGHT_DIR, -1.0f), h->n);
	const float r_dot_v = -v_dot(light_refl, rd);
	if (r_dot_v > 0.0f) {
		const float s = powf(r_dot_v, h->mat->shininess) * h->mat->spec;
		color = v_add(color, v_scale(LIGHT_COLOR, s));
	}

	return color;
}

/*
 * Recursive trace. `weight` is how much this ray can still change the final
 * pixel; once a reflection would add less than MIN_WEIGHT, it is not traced.
 * That is what stops the plastic spheres paying for 3 bounces of a 6% sheen.
 */
static Vec3 trace(Vec3 ro, Vec3 rd, int depth, float weight)
{
	Hit h = { 0 }; /* only read after a hit; zeroed to quiet -Wuninitialized */
	if (!scene_intersect(ro, rd, RAY_EPS, FAR_T, &h))
		return sky_color(rd);

	/* Far floor is entirely faded into the sky: skip all the shading. */
	if (h.is_floor && h.t >= FADE_END)
		return sky_color(rd);

	const Material *m = h.mat;
	Vec3 color = shade_direct(&h, albedo_at(&h), rd);

	float refl = m->reflectivity;
	if (m->fresnel) {
		/* Schlick's approximation. */
		const float f = 1.0f - clampf(-v_dot(rd, h.n), 0.0f, 1.0f);
		const float f5 = f * f * f * f * f;
		refl += (1.0f - refl) * f5;
	}

	if (depth < MAX_DEPTH && refl * weight > MIN_WEIGHT) {
		const Vec3 refl_dir = v_norm(v_reflect(rd, h.n));
		const Vec3 refl_origin = v_add(h.p, v_scale(h.n, RAY_EPS));
		const Vec3 reflected = trace(refl_origin, refl_dir, depth + 1,
		                             weight * refl);
		color = v_lerp(color, v_mul(reflected, m->refl_tint), refl);
	}

	if (h.is_floor && h.t > FADE_START) {
		const float f = (h.t - FADE_START) / (FADE_END - FADE_START);
		color = v_lerp(color, sky_color(rd), f);
	}

	return color;
}

/* ------------------------------------------------------------------ CAMERA */

void orbit_default(Orbit *o)
{
	o->yaw = 1.85f;
	o->pitch = 0.32f;
	o->dist = 5.0f;
	o->target = v3(0.0f, 0.40f, 0.20f);
}

void orbit_clamp(Orbit *o)
{
	const float two_pi = 2.0f * (float)M_PI;

	o->yaw = fmodf(o->yaw, two_pi);
	o->pitch = clampf(o->pitch, ORBIT_PITCH_MIN, ORBIT_PITCH_MAX);
	o->dist = clampf(o->dist, ORBIT_DIST_MIN, ORBIT_DIST_MAX);
}

void camera_from_orbit(Camera *cam, const Orbit *o)
{
	const float cp = cosf(o->pitch);
	const Vec3 offset = v3(cp * sinf(o->yaw), sinf(o->pitch), cp * cosf(o->yaw));

	cam->origin = v_add(o->target, v_scale(offset, o->dist));
	cam->forward = v_scale(offset, -1.0f);
	cam->right = v_norm(v_cross(cam->forward, v3(0.0f, 1.0f, 0.0f)));
	cam->up = v_cross(cam->right, cam->forward);
	cam->tan_half_fov = tanf(FOV_DEG * 0.5f * (float)M_PI / 180.0f);
	cam->aspect = (float)SCREEN_W / (float)SCREEN_H;
}

/* Primary ray through a point on the image plane, in pixel coordinates. */
static Vec3 camera_ray(const Camera *cam, float px, float py)
{
	const float sx = (2.0f * (px / (float)SCREEN_W) - 1.0f) *
	                 cam->aspect * cam->tan_half_fov;
	const float sy = (1.0f - 2.0f * (py / (float)SCREEN_H)) * cam->tan_half_fov;

	return v_norm(v_add(v_add(v_scale(cam->right, sx), v_scale(cam->up, sy)),
	                    cam->forward));
}

/* ------------------------------------------------------------------ OUTPUT */

/* Linear [0,1] -> gamma-encoded byte. Replaces three powf() calls per pixel. */
#define GAMMA_LUT_SIZE 4096
static uint8_t gamma_lut[GAMMA_LUT_SIZE];

static uint8_t aa_mask[SCREEN_W * SCREEN_H];

void render_init(void)
{
	for (int i = 0; i < GAMMA_LUT_SIZE; i++) {
		const float lin = (float)i / (float)(GAMMA_LUT_SIZE - 1);
		gamma_lut[i] = (uint8_t)(powf(lin, 1.0f / 2.2f) * 255.0f + 0.5f);
	}

	LIGHT_DIR = v_norm(LIGHT_DIR_RAW);

	/* Bounding sphere: centre of the objects' extents, radius to the
	 * farthest point of any object. */
	Vec3 lo = v3(FAR_T, FAR_T, FAR_T), hi = v3(-FAR_T, -FAR_T, -FAR_T);
	for (int i = 0; i < SCENE_COUNT; i++) {
		const Object *o = &SCENE[i];
		Vec3 a = o->a, b = o->b;
		if (o->kind == OBJ_SPHERE) {
			const float r = o->b.x;
			a = v_sub(o->a, v3(r, r, r));
			b = v_add(o->a, v3(r, r, r));
		}
		lo = v3(fminf(lo.x, a.x), fminf(lo.y, a.y), fminf(lo.z, a.z));
		hi = v3(fmaxf(hi.x, b.x), fmaxf(hi.y, b.y), fmaxf(hi.z, b.z));
	}
	bound_c = v_scale(v_add(lo, hi), 0.5f);
	const Vec3 half = v_scale(v_sub(hi, lo), 0.5f);
	bound_r2 = v_dot(half, half) * 1.0001f;
}

static inline uint8_t encode(float v)
{
	const float c = clampf(v, 0.0f, 1.0f);
	return gamma_lut[(int)(c * (float)(GAMMA_LUT_SIZE - 1) + 0.5f)];
}

/* Column-major BGR8 with the origin bottom-left; see render.h. */
static inline uint8_t *pixel_at(uint8_t *img, int x, int y)
{
	return img + 3 * (x * SCREEN_H + (SCREEN_H - 1 - y));
}

static void fill_block(uint8_t *img, int x0, int y0, int size, Vec3 c)
{
	const uint8_t r = encode(c.x), g = encode(c.y), b = encode(c.z);
	const int x1 = (x0 + size < SCREEN_W) ? x0 + size : SCREEN_W;
	const int y1 = (y0 + size < SCREEN_H) ? y0 + size : SCREEN_H;

	for (int x = x0; x < x1; x++) {
		for (int y = y0; y < y1; y++) {
			uint8_t *px = pixel_at(img, x, y);
			px[0] = b;
			px[1] = g;
			px[2] = r;
		}
	}
}

/* ------------------------------------------------------------------ RENDER */

int pass_block(int pass)
{
	static const int blocks[PASS_COUNT] = { 8, 4, 2, 1, 1 };
	return (pass >= 0 && pass < PASS_COUNT) ? blocks[pass] : 1;
}

/* Rotated-grid 4x pattern: better on near-horizontal and near-vertical edges
 * than a square 2x2 grid for the same ray count. */
static const float AA_OFFSETS[4][2] = {
	{ 0.375f, 0.125f }, { 0.875f, 0.375f }, { 0.125f, 0.625f }, { 0.625f, 0.875f },
};

void render_rows(uint8_t *img, const Camera *cam, int pass,
                 int y0, int y1, int x_start, int x_step)
{
	const int block = pass_block(pass);

	for (int y = y0; y < y1; y += block) {
		if (pass == PASS_AA) {
			for (int x = x_start; x < SCREEN_W; x += x_step) {
				if (!aa_mask[y * SCREEN_W + x])
					continue;

				Vec3 acc = v3(0.0f, 0.0f, 0.0f);
				for (int s = 0; s < 4; s++) {
					const Vec3 dir = camera_ray(cam,
					                            (float)x + AA_OFFSETS[s][0],
					                            (float)y + AA_OFFSETS[s][1]);
					acc = v_add(acc, trace(cam->origin, dir, 0, 1.0f));
				}
				fill_block(img, x, y, 1, v_scale(acc, 0.25f));
			}
			continue;
		}

		const float half = 0.5f * (float)block;
		for (int x = x_start; x < SCREEN_W; x += x_step) {
			const Vec3 dir = camera_ray(cam, (float)x + half, (float)y + half);
			fill_block(img, x, y, block, trace(cam->origin, dir, 0, 1.0f));
		}
	}
}

void render_band(uint8_t *img, const Camera *cam, int pass, int y0, int y1)
{
	render_rows(img, cam, pass, y0, y1, 0, pass_block(pass));
}

static inline int channel_diff(const uint8_t *a, const uint8_t *b)
{
	int d = 0;
	for (int c = 0; c < 3; c++) {
		const int e = (a[c] > b[c]) ? a[c] - b[c] : b[c] - a[c];
		if (e > d)
			d = e;
	}
	return d;
}

int render_build_aa_mask(const uint8_t *img)
{
	uint8_t *const im = (uint8_t *)img; /* pixel_at() is shared; read only */
	int count = 0;

	memset(aa_mask, 0, sizeof(aa_mask));

	for (int y = 0; y < SCREEN_H; y++) {
		for (int x = 0; x < SCREEN_W; x++) {
			const uint8_t *p = pixel_at(im, x, y);

			if (x + 1 < SCREEN_W &&
			    channel_diff(p, pixel_at(im, x + 1, y)) > AA_THRESHOLD) {
				aa_mask[y * SCREEN_W + x] = 1;
				aa_mask[y * SCREEN_W + x + 1] = 1;
			}
			if (y + 1 < SCREEN_H &&
			    channel_diff(p, pixel_at(im, x, y + 1)) > AA_THRESHOLD) {
				aa_mask[y * SCREEN_W + x] = 1;
				aa_mask[(y + 1) * SCREEN_W + x] = 1;
			}
		}
	}

	for (int i = 0; i < SCREEN_W * SCREEN_H; i++)
		count += aa_mask[i];
	return count;
}
