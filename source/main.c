/*
 * main.c -- 3DS front end for the ray tracer in render.c (libctru / devkitARM)
 *
 * The renderer draws into its own image in the top screen's native layout,
 * a band of rows at a time. This file decides which band to draw next, copies
 * the image to the screen, reads the controls, and on a New 3DS hands half of
 * every band to the second core.
 *
 * A frame is built progressively (see render.h): a coarse 8x8-block preview
 * first, then sharper passes, then anti-aliasing on edges only. Input is read
 * between bands, never more than about 60 ms apart, so the camera always
 * responds -- moving it restarts from the coarse preview.
 *
 * Controls:
 *   Circle Pad / D-Pad  orbit the camera
 *   L / R               zoom out / in
 *   SELECT              reset the view
 *   Y                   check GitHub for an update
 *   START               exit
 */

#include <3ds.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "render.h"

/* ------------------------------------------------------------------ CONFIG */

/* Updater. APP_VERSION is compared against the tag of the latest GitHub
 * release -- bump it whenever a new release is cut, or the app will offer to
 * install a build it is already running. */
#define APP_VERSION "1.1.0"
#define UPDATE_LATEST_URL \
	"https://github.com/stevenjc2009-byte/raytracer3ds/releases/latest"
#define UPDATE_CIA_URL \
	"https://github.com/stevenjc2009-byte/raytracer3ds/releases/latest/download/raytracer3ds.cia"
#define UPDATE_USER_AGENT "raytracer3ds-updater/" APP_VERSION
#define DL_CHUNK (16 * 1024) /* download / CIA-write granularity */
#define MAX_REDIRECTS 8      /* redirect chain depth before giving up */

/* Rendering budget per main-loop iteration before the screen is updated and
 * the controls are read again. */
#define FRAME_BUDGET_MS 60

/* Camera speeds, per second at full deflection. */
#define ORBIT_YAW_SPEED 1.6f   /* radians */
#define ORBIT_PITCH_SPEED 1.0f /* radians */
#define ZOOM_SPEED 2.5f        /* world units */
#define CPAD_DEADZONE 18       /* Circle Pad reads roughly -156..156 */
#define CPAD_RANGE 150.0f

/* ----------------------------------------------------------------- DISPLAY */

/* The image the renderer draws into. It outlives buffer swaps, which is the
 * point: the top screen is double buffered, so drawing into the framebuffer
 * directly would leave every other frame half stale. */
static u8 image[IMAGE_BYTES];

/* Copy the image to the top screen and present both screens. */
static void present(void)
{
	u16 fb_w, fb_h;
	u8 *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fb_w, &fb_h);
	memcpy(fb, image, IMAGE_BYTES);

	gfxFlushBuffers();
	gfxSwapBuffers();
	gspWaitForVBlank();
}

/* Write a status line into the updater's region of the bottom console.
 * Row 10 and below; \x1b[K clears the rest of the line so shorter messages
 * do not leave tails of longer ones behind. */
static void status(int row, const char *fmt, ...)
{
	va_list args;

	printf("\x1b[%d;1H\x1b[K", 10 + row);

	va_start(args, fmt);
	vprintf(fmt, args);
	va_end(args);

	present();
}

/* ------------------------------------------------------------- SECOND CORE */

/*
 * On a New 3DS the app may run a thread on core 2, which is otherwise idle.
 * Each band is split between the two cores by alternating columns of blocks,
 * so both get the same mix of sky and scene and finish at about the same time.
 *
 * On an Old 3DS (or if the thread cannot be created) everything runs on the
 * main core. Core 1 exists there too, but the system keeps most of it.
 */
static Thread worker;
static int worker_running;
static LightEvent worker_go;
static LightEvent worker_done;
static volatile int worker_quit;

static struct {
	const Camera *cam;
	int pass;
	int y0;
	int y1;
	int x_start;
	int x_step;
} job;

static void worker_main(void *arg)
{
	(void)arg;

	for (;;) {
		LightEvent_Wait(&worker_go);
		if (worker_quit)
			break;

		render_rows(image, job.cam, job.pass, job.y0, job.y1,
		            job.x_start, job.x_step);
		LightEvent_Signal(&worker_done);
	}
}

static void worker_start(void)
{
	bool is_new = false;

	APT_CheckNew3DS(&is_new);
	if (!is_new)
		return;

	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);

	LightEvent_Init(&worker_go, RESET_ONESHOT);
	LightEvent_Init(&worker_done, RESET_ONESHOT);

	worker = threadCreate(worker_main, NULL, 32 * 1024, prio, 2, false);
	worker_running = (worker != NULL);
}

static void worker_stop(void)
{
	if (!worker_running)
		return;

	worker_quit = 1;
	LightEvent_Signal(&worker_go);
	threadJoin(worker, U64_MAX);
	threadFree(worker);
	worker_running = 0;
}

/* Render rows [y0, y1) of one pass, on both cores when there are two. */
static void draw_band(const Camera *cam, int pass, int y0, int y1)
{
	if (!worker_running) {
		render_band(image, cam, pass, y0, y1);
		return;
	}

	const int block = pass_block(pass);

	job.cam = cam;
	job.pass = pass;
	job.y0 = y0;
	job.y1 = y1;
	job.x_start = block;
	job.x_step = 2 * block;
	LightEvent_Signal(&worker_go);

	render_rows(image, cam, pass, y0, y1, 0, 2 * block);

	LightEvent_Wait(&worker_done);
}

/* ---------------------------------------------------------------- UPDATER */

static void parse_version(const char *s, int out[3])
{
	out[0] = out[1] = out[2] = 0;

	if (*s == 'v' || *s == 'V')
		s++;

	int field = 0;
	while (*s && field < 3) {
		if (*s >= '0' && *s <= '9')
			out[field] = out[field] * 10 + (*s - '0');
		else if (*s == '.')
			field++;
		else
			break; /* stop at any suffix, e.g. "1.2.0-beta" */
		s++;
	}
}

/* Strictly newer, so re-running the current version never offers an install. */
static int version_is_newer(const char *candidate, const char *current)
{
	int a[3], b[3];

	parse_version(candidate, a);
	parse_version(current, b);

	for (int i = 0; i < 3; i++) {
		if (a[i] != b[i])
			return a[i] > b[i];
	}

	return 0;
}

static int is_redirect(u32 status)
{
	return status == 301 || status == 302 || status == 303 ||
	       status == 307 || status == 308;
}

/*
 * Open a GET and send the request headers.
 *
 * SSL verification is disabled: the 3DS certificate store predates GitHub's
 * current CA chain, so the built-in check rejects the connection outright.
 * That makes the response untrusted input -- it is written straight into a CIA
 * install handle, and nothing here authenticates it beyond coming from the
 * expected host.
 */
static Result http_open(httpcContext *ctx, const char *url)
{
	Result rc = httpcOpenContext(ctx, HTTPC_METHOD_GET, url, 1);
	if (R_FAILED(rc))
		return rc;

	httpcSetSSLOpt(ctx, SSLCOPT_DisableVerify);
	httpcSetKeepAlive(ctx, HTTPC_KEEPALIVE_ENABLED);
	httpcAddRequestHeaderField(ctx, "User-Agent", UPDATE_USER_AGENT);
	httpcAddRequestHeaderField(ctx, "Connection", "Keep-Alive");

	return httpcBeginRequest(ctx);
}

/*
 * Read the tag of the latest release out of the redirect that GitHub serves
 * for /releases/latest -- its Location ends in /releases/tag/vX.Y.Z.
 *
 * Deliberately NOT the REST API: that is rate limited to 60 requests per hour
 * per IP, and the limit is shared, so it is routinely already exhausted before
 * the console ever asks. The redirect has no such limit.
 */
static int update_fetch_latest_tag(char *tag, size_t tag_size)
{
	httpcContext ctx;
	char location[512];
	u32 code = 0;

	Result rc = http_open(&ctx, UPDATE_LATEST_URL);
	if (R_FAILED(rc)) {
		status(0, "Request failed: 0x%08lX", (unsigned long)rc);
		return 0;
	}

	rc = httpcGetResponseStatusCode(&ctx, &code);
	if (R_FAILED(rc)) {
		status(0, "No status code: 0x%08lX", (unsigned long)rc);
		httpcCloseContext(&ctx);
		return 0;
	}

	if (!is_redirect(code)) {
		status(0, "Expected a redirect, got HTTP %lu", (unsigned long)code);
		httpcCloseContext(&ctx);
		return 0;
	}

	rc = httpcGetResponseHeader(&ctx, "Location", location, sizeof(location));
	httpcCloseContext(&ctx);

	if (R_FAILED(rc)) {
		status(0, "No Location header: 0x%08lX", (unsigned long)rc);
		return 0;
	}

	const char *last = strrchr(location, '/');
	if (!last || !last[1]) {
		status(0, "Could not parse a tag from the redirect");
		return 0;
	}

	strncpy(tag, last + 1, tag_size - 1);
	tag[tag_size - 1] = '\0';
	return 1;
}

/*
 * Download the release asset and stream it straight into a CIA install handle.
 *
 * libctru's httpc does not follow redirects, and the asset URL bounces to
 * objects.githubusercontent.com, so the chain is walked by hand. The payload is
 * never buffered whole -- each chunk goes to the install handle as it arrives,
 * so memory use is DL_CHUNK regardless of how large the CIA grows.
 */
static int update_download_and_install(void)
{
	char url[512];
	char location[512];
	httpcContext ctx;
	u32 code = 0;
	int hop;

	strncpy(url, UPDATE_CIA_URL, sizeof(url) - 1);
	url[sizeof(url) - 1] = '\0';

	for (hop = 0; hop <= MAX_REDIRECTS; hop++) {
		Result rc = http_open(&ctx, url);
		if (R_FAILED(rc)) {
			status(0, "Download request failed: 0x%08lX", (unsigned long)rc);
			return 0;
		}

		rc = httpcGetResponseStatusCode(&ctx, &code);
		if (R_FAILED(rc)) {
			status(0, "No status code: 0x%08lX", (unsigned long)rc);
			httpcCloseContext(&ctx);
			return 0;
		}

		if (!is_redirect(code))
			break;

		rc = httpcGetResponseHeader(&ctx, "Location", location,
		                            sizeof(location));
		httpcCloseContext(&ctx);
		if (R_FAILED(rc)) {
			status(0, "Redirect with no Location: 0x%08lX",
			       (unsigned long)rc);
			return 0;
		}

		strncpy(url, location, sizeof(url) - 1);
		url[sizeof(url) - 1] = '\0';
	}

	if (hop > MAX_REDIRECTS) {
		status(0, "Too many redirects (%d)", MAX_REDIRECTS);
		return 0;
	}

	if (code != 200) {
		status(0, "HTTP %lu downloading the CIA", (unsigned long)code);
		httpcCloseContext(&ctx);
		return 0;
	}

	u32 downloaded = 0, total = 0;
	httpcGetDownloadSizeState(&ctx, &downloaded, &total);

	Handle cia = 0;
	Result rc = AM_StartCiaInstall(MEDIATYPE_SD, &cia);
	if (R_FAILED(rc)) {
		status(0, "AM_StartCiaInstall failed: 0x%08lX", (unsigned long)rc);
		httpcCloseContext(&ctx);
		return 0;
	}

	static u8 chunk[DL_CHUNK];
	u64 offset = 0;
	int ok = 1;

	for (;;) {
		u32 got = 0;
		rc = httpcDownloadData(&ctx, chunk, sizeof(chunk), &got);

		if (got > 0) {
			u32 written = 0;
			Result wrc = FSFILE_Write(cia, &written, offset, chunk, got, 0);

			if (R_FAILED(wrc)) {
				status(0, "CIA write failed: 0x%08lX", (unsigned long)wrc);
				ok = 0;
				break;
			}
			if (written != got) {
				status(0, "Short CIA write: %lu of %lu bytes",
				       (unsigned long)written, (unsigned long)got);
				ok = 0;
				break;
			}

			offset += got;
			if (total)
				status(1, "Installing... %lu%%  (%lu / %lu bytes)",
				       (unsigned long)(offset * 100 / total),
				       (unsigned long)offset, (unsigned long)total);
			else
				status(1, "Installing... %lu bytes",
				       (unsigned long)offset);
		}

		if (rc == (Result)HTTPC_RESULTCODE_DOWNLOADPENDING)
			continue; /* more data to come */

		if (R_FAILED(rc)) {
			status(0, "Download failed: 0x%08lX", (unsigned long)rc);
			ok = 0;
		}
		break;
	}

	httpcCloseContext(&ctx);

	if (!ok || offset == 0) {
		if (offset == 0 && ok)
			status(0, "Download was empty -- nothing installed");
		AM_CancelCIAInstall(cia);
		return 0;
	}

	rc = AM_FinishCiaInstall(cia);
	if (R_FAILED(rc)) {
		status(0, "AM_FinishCiaInstall failed: 0x%08lX", (unsigned long)rc);
		return 0;
	}

	return 1;
}

/* Wait for a single button out of `mask`, returning which one was pressed.
 * Used for the install confirmation -- an install is not something to start
 * off the same keypress that asked for the check. */
static u32 wait_for_keys(u32 mask)
{
	while (aptMainLoop()) {
		hidScanInput();

		const u32 down = hidKeysDown();
		if (down & mask)
			return down & mask;

		gspWaitForVBlank();
	}

	return 0;
}

/* Y-button entry point: check, confirm, install. */
static void run_update_check(void)
{
	char tag[64];

	status(0, "Checking for updates...");
	status(1, "");
	status(2, "");

	Result rc = httpcInit(0);
	if (R_FAILED(rc)) {
		status(0, "httpcInit failed: 0x%08lX", (unsigned long)rc);
		return;
	}

	rc = amInit();
	if (R_FAILED(rc)) {
		status(0, "amInit failed: 0x%08lX (am:net/am:u denied?)",
		       (unsigned long)rc);
		httpcExit();
		return;
	}

	if (!update_fetch_latest_tag(tag, sizeof(tag)))
		goto done; /* the fetch already printed why */

	if (!version_is_newer(tag, APP_VERSION)) {
		status(0, "Up to date. Running v%s, latest is %s",
		       APP_VERSION, tag);
		goto done;
	}

	status(0, "Update available: %s (running v%s)", tag, APP_VERSION);
	status(1, "A = download and install, B = cancel");

	if (!(wait_for_keys(KEY_A | KEY_B) & KEY_A)) {
		status(0, "Update cancelled.");
		status(1, "");
		goto done;
	}

	status(0, "Downloading %s ...", tag);

	if (update_download_and_install()) {
		status(0, "Installed %s. Exit and relaunch to run it.", tag);
		status(1, "");
	}
	/* On failure the installer printed the specific error already. */

done:
	amExit();
	httpcExit();
}

/* -------------------------------------------------------------------- MAIN */

static const char *const PASS_NAMES[PASS_COUNT] = {
	"preview 1/8", "1/4 res", "1/2 res", "full res", "anti-alias",
};

/* Read the controls into the orbit. Returns 1 if the view changed. */
static int update_orbit(Orbit *o, u32 held, u32 down, float dt)
{
	const Orbit before = *o;

	if (down & KEY_SELECT) {
		orbit_default(o);
		return 1;
	}

	circlePosition cp;
	hidCircleRead(&cp);

	float dx = 0.0f, dy = 0.0f;
	if (cp.dx > CPAD_DEADZONE || cp.dx < -CPAD_DEADZONE)
		dx = (float)cp.dx / CPAD_RANGE;
	if (cp.dy > CPAD_DEADZONE || cp.dy < -CPAD_DEADZONE)
		dy = (float)cp.dy / CPAD_RANGE;

	if (held & KEY_DLEFT)
		dx = -1.0f;
	if (held & KEY_DRIGHT)
		dx = 1.0f;
	if (held & KEY_DUP)
		dy = 1.0f;
	if (held & KEY_DDOWN)
		dy = -1.0f;

	/* Pushing right swings the camera round to the right. */
	o->yaw += dx * ORBIT_YAW_SPEED * dt;
	o->pitch += dy * ORBIT_PITCH_SPEED * dt;
	if (held & KEY_L)
		o->dist += ZOOM_SPEED * dt;
	if (held & KEY_R)
		o->dist -= ZOOM_SPEED * dt;

	orbit_clamp(o);

	return o->yaw != before.yaw || o->pitch != before.pitch ||
	       o->dist != before.dist;
}

static void draw_help(void)
{
	printf("\x1b[1;1H3DS software ray tracer  v%s\n", APP_VERSION);
	printf("cores: %s\n", worker_running ? "2 (New 3DS)" : "1");
	printf("\n");
	printf("Circle Pad / D-Pad  orbit\n");
	printf("L / R               zoom out / in\n");
	printf("SELECT              reset view\n");
	printf("Y                   check for updates\n");
	printf("START               exit\n");
}

int main(int argc, char **argv)
{
	(void)argc;
	(void)argv;

	gfxInitDefault();
	gfxSet3D(false);

	/* On a New 3DS this unlocks the 804MHz clock and the L2 cache; on an
	 * Old 3DS it is a no-op. Purely a speed knob. */
	osSetSpeedupEnable(true);

	consoleInit(GFX_BOTTOM, NULL);

	render_init();
	worker_start();
	draw_help();

	Orbit orbit;
	orbit_default(&orbit);
	Camera cam;
	camera_from_orbit(&cam, &orbit);

	int pass = 0;    /* pass in progress; PASS_COUNT = image complete  */
	int row = 0;     /* next band within the pass                       */
	u64 frame_start = osGetTime();
	u64 last_tick = frame_start;

	while (aptMainLoop()) {
		hidScanInput();
		const u32 down = hidKeysDown();
		const u32 held = hidKeysHeld();

		if (down & KEY_START)
			break;
		if (down & KEY_Y) {
			run_update_check();
			last_tick = osGetTime(); /* do not count the check as motion time */
		}

		const u64 now = osGetTime();
		float dt = (float)(now - last_tick) / 1000.0f;
		if (dt > 0.1f)
			dt = 0.1f; /* a long stall should not fling the camera */
		last_tick = now;

		if (update_orbit(&orbit, held, down, dt)) {
			camera_from_orbit(&cam, &orbit);
			pass = 0;
			row = 0;
			frame_start = now;
		}

		if (pass >= PASS_COUNT) {
			/* Finished: nothing to do until the controls move. */
			gspWaitForVBlank();
			continue;
		}

		const u64 budget_start = osGetTime();
		while (pass < PASS_COUNT &&
		       osGetTime() - budget_start < FRAME_BUDGET_MS) {
			const int y1 = (row + BAND_ROWS < SCREEN_H) ? row + BAND_ROWS
			                                            : SCREEN_H;
			draw_band(&cam, pass, row, y1);
			row = y1;

			if (row >= SCREEN_H) {
				row = 0;
				pass++;
				if (pass == PASS_AA)
					render_build_aa_mask(image);
			}
		}

		const u64 elapsed = osGetTime() - frame_start;
		if (pass < PASS_COUNT)
			printf("\x1b[15;1H\x1b[K%-11s %3d%%   %6llu ms",
			       PASS_NAMES[pass], row * 100 / SCREEN_H,
			       (unsigned long long)elapsed);
		else
			printf("\x1b[15;1H\x1b[Kdone          %6llu ms",
			       (unsigned long long)elapsed);

		present();
	}

	worker_stop();
	gfxExit();
	return 0;
}
