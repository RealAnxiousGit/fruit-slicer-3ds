// Nintendo 3DS entry point: system services, buttons and the stylus.
#include <stdio.h>
#include <sys/stat.h>

#include "adpcm.h"
#include "app.h"
#include "common.h"
#include "mods.h"
#include "port_api.h"

namespace port {
struct AssetFile {
	FILE* f;
	u8* mem;
	size_t memSize;
	size_t memPos;
	// A stream (music): a lower-priority thread reads into `out` while the game waits for the screen.
	Thread reader;
	bool streaming;
	u8* out;
	size_t want;
	s16* unpackTo;         // set for a packed song, which counts as done only once all of it is unpacked
	size_t unpackedBytes;
	volatile size_t have;  // bytes read from the file
	volatile size_t done;  // bytes ready for the game
	volatile bool failed, stop;
};
static AssetFile sAssets[8];

AssetFile* assetOpenRaw(const char* path) {
	char full[96];
	snprintf(full, sizeof full, "romfs:/%s", path);
	for (auto& a : sAssets) {
		if (a.f || a.mem) continue;
		a = {};
		a.f = fopen(full, "rb");
		return a.f ? &a : nullptr;
	}
	return nullptr;
}

AssetFile* assetOpen(const char* path) {
	u8* buf = nullptr;
	size_t sz = 0;
	if (mods::readAudioAsFsa1(path, &buf, &sz)) {
		for (auto& a : sAssets) {
			if (a.f || a.mem) continue;
			a = {};
			a.mem = buf;
			a.memSize = sz;
			a.memPos = 0;
			return &a;
		}
		free(buf);
	}
	return assetOpenRaw(path);
}

static constexpr size_t kStreamChunk = 16 * 1024;  // small, so stopping a stream never waits long

static constexpr u32 kUnpackChunk = 8192;  // samples between checks for a stream being stopped

// The packed bytes have all arrived at the end of the buffer: unpack them over itself, front to back.
static void streamUnpack(AssetFile* a) {
	const u32 frames = (u32)(a->unpackedBytes / 2);
	AdpcmState state = adpcmStart(a->out);
	const u8* nibbles = a->out + kAdpcmHeader;
	for (u32 i = 0; i < frames && !a->stop; i += kUnpackChunk) {
		const u32 n = frames - i < kUnpackChunk ? frames - i : kUnpackChunk;
		adpcmUnpack(state, nibbles, i, n, a->unpackTo);
	}
	if (a->stop) return;
	__sync_synchronize();
	a->done = a->unpackedBytes;
}

static void streamMain(void* arg) {
	AssetFile* a = (AssetFile*)arg;
	while (!a->stop && a->have < a->want) {
		size_t n = a->want - a->have;
		if (n > kStreamChunk) n = kStreamChunk;
		size_t got = 0;
		if (a->mem) {
			size_t avail = a->memPos < a->memSize ? a->memSize - a->memPos : 0;
			got = n < avail ? n : avail;
			if (got > 0) memcpy(a->out + a->have, a->mem + a->memPos, got);
			a->memPos += got;
		} else {
			got = fread(a->out + a->have, 1, n, a->f);
		}
		__sync_synchronize();  // the bytes are in before the count says so
		a->have = a->have + got;
		if (!a->unpackTo) a->done = a->have;
		if (got != n) {
			a->failed = true;
			return;
		}
	}
	if (a->unpackTo && a->have == a->want) streamUnpack(a);
}

void streamStart(AssetFile* a, void* out, size_t bytes, size_t packedBytes) {
	if (a->streaming) return;
	a->streaming = true;
	a->out = (u8*)out;
	a->want = bytes;
	a->unpackTo = nullptr;
	if (packedBytes) {
		a->unpackTo = (s16*)out;
		a->unpackedBytes = bytes;
		a->out = (u8*)out + bytes + kAdpcmRoom - packedBytes;
		a->want = packedBytes;
	}
	a->have = a->done = 0;
	a->failed = a->stop = false;
	// Just below the game's own priority, on the game's core: it only runs while the game is waiting.
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	a->reader = threadCreate(streamMain, a, 16 * 1024, prio < 0x3F ? prio + 1 : 0x3F, -2, false);
}

long streamDone(AssetFile* a) {
	if (!a->streaming) return 0;
	if (!a->reader && !a->failed && a->have < a->want) {
		// No thread to spare: read a piece a frame, as before.
		size_t n = a->want - a->have;
		if (n > 24 * 1024) n = 24 * 1024;
		size_t got = 0;
		if (a->mem) {
			size_t avail = a->memPos < a->memSize ? a->memSize - a->memPos : 0;
			got = n < avail ? n : avail;
			if (got > 0) memcpy(a->out + a->have, a->mem + a->memPos, got);
			a->memPos += got;
		} else {
			got = fread(a->out + a->have, 1, n, a->f);
		}
		a->have = a->have + got;
		if (got != n) a->failed = true;
		else if (!a->unpackTo) a->done = a->have;
		else if (a->have == a->want) streamUnpack(a);
	}
	return a->failed ? -1 : (long)a->done;
}
size_t assetRead(void* out, size_t bytes, AssetFile* a) {
	if (a->mem) {
		size_t avail = a->memPos < a->memSize ? a->memSize - a->memPos : 0;
		size_t take = bytes < avail ? bytes : avail;
		if (take > 0) memcpy(out, a->mem + a->memPos, take);
		a->memPos += take;
		return take;
	}
	return fread(out, 1, bytes, a->f);
}
long assetSize(AssetFile* a) {
	if (a->mem) return (long)a->memSize;
	long at = ftell(a->f);
	fseek(a->f, 0, SEEK_END);
	long n = ftell(a->f);
	fseek(a->f, at, SEEK_SET);
	return n;
}
void assetClose(AssetFile* a) {
	if (a->reader) {
		// The reader is still writing into memory the caller is about to free: stop it first.
		a->stop = true;
		threadJoin(a->reader, U64_MAX);
		threadFree(a->reader);
		a->reader = nullptr;
	}
	a->streaming = false;
	if (a->f) fclose(a->f);
	a->f = nullptr;
	if (a->mem) free(a->mem);
	a->mem = nullptr;
	a->memSize = a->memPos = 0;
}

// The Lab keeps its own folder, so a test run never touches a player's save.
#ifdef LAB
#define DATA_DIR "sdmc:/3ds/FruitSlicerLab"
#elif defined(BOSS_TEST_APP)
#define DATA_DIR "sdmc:/3ds/FruitSlicerBossTest"
#else
#define DATA_DIR "sdmc:/3ds/FruitSlicer"
#endif
void dataPath(char* out, size_t size, const char* name) { snprintf(out, size, DATA_DIR "/%s", name); }
void ensureDataDir() {
	mkdir("sdmc:/3ds", 0777);
	mkdir(DATA_DIR, 0777);
#ifdef LAB
	remove(DATA_DIR "/save.bin");  // every Lab run starts fresh
#endif
}
bool running() { return aptMainLoop(); }

static char sTyped[64];  // the keyboard hands back UTF-8, which is longer than the letters it holds
static int sTypeResult, sTypeMax;
static bool sTyping, sTypeNumeric;
void textStart(const char* current, int maxLen, bool numericOnly, const char* hint) {
	sTypeMax = maxLen < (int)sizeof sTyped - 1 ? maxLen : (int)sizeof sTyped - 1;
	sTypeNumeric = numericOnly;
#ifdef AUTOTEST
	(void)hint;
	snprintf(sTyped, sizeof sTyped, "%s", current ? current : "");
	sTypeResult = 0;
	sTyping = true;
#else
	SwkbdState kb;
	swkbdInit(&kb, numericOnly ? SWKBD_TYPE_NUMPAD : SWKBD_TYPE_QWERTY, 2, maxLen);
	swkbdSetInitialText(&kb, current);
	swkbdSetHintText(&kb, hint && hint[0] ? hint : (numericOnly ? "Enter number" : "Enter text"));
	sTyped[0] = 0;
	sTypeResult = swkbdInputText(&kb, sTyped, sizeof sTyped) == SWKBD_BUTTON_CONFIRM ? 1 : -1;
	sTyping = true;
#endif
}
int textPoll(char* out, size_t size) {
	snprintf(out, size, "%s", sTyped);
	return sTypeResult;
}
void textStop() {
	sTyping = false;
	sTypeNumeric = false;
}
#ifdef AUTOTEST
void testTextInject(const char* s) {
	if (!sTyping || sTypeResult || !s) return;
	for (int n = (int)strlen(sTyped); *s && n < sTypeMax; s++) {
		if ((unsigned char)*s >= 128) continue;
		if (sTypeNumeric && (*s < '0' || *s > '9')) continue;
		sTyped[n++] = *s;
		sTyped[n] = 0;
	}
}
void testTextBackspace() {
	if (!sTyping || sTypeResult) return;
	const size_t n = strlen(sTyped);
	if (n) sTyped[n - 1] = 0;
}
void testTextFinish(bool accept) {
	if (sTyping && !sTypeResult) sTypeResult = accept ? 1 : -1;
}
#endif
bool screenshotTriggered() { return false; }
bool nextScreenshotPath(char*, int) { return false; }
bool quickRestartTriggered() { return false; }
void restartApp() {}
void clipboardSet(const char*) {}
bool clipboardGet(char* out, int size) {
	if (out && size > 0) out[0] = 0;
	return false;
}
void textEdStart() {}
void textEdStop() {}
bool textEdActive() { return false; }
bool textEdPoll(TextKeyEvent*) { return false; }
}  // namespace port

static aptHookCookie sAptCookie;

static void onApt(APT_HookType hook, void*) {
	if (hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP) app::notifySuspended();
}

int main() {
	romfsInit();
	port::updateTidy();
#if defined(AUTOTEST) || defined(TEST_DLOG)
	consoleDebugInit(debugDevice_SVC);  // stderr goes to svcOutputDebugString, visible in Azahar's log
#endif
	osSetSpeedupEnable(true);  // New 3DS: 804 MHz + L2 cache; no effect on Old 3DS
	APT_CheckNew3DS(&gIsNew3ds);
	cfguInit();
	u8 model = CFG_MODEL_3DS;
	if (R_SUCCEEDED(CFGU_GetSystemModel(&model))) gHas3dScreen = model != CFG_MODEL_2DS && model != CFG_MODEL_N2DSXL;
	gRng.s = (u32)osGetTime() | 1;

	if (!app::init()) {
		// Without romfs there is nothing to draw; bail out instead of crashing.
		cfguExit();
		romfsExit();
		return 1;
	}
	hidSetRepeatParameters(20, 5);
	// The New 3DS C-Stick comes through ir:rst. An Old 3DS (or a Circle Pad Pro) just goes without it.
	bool cstick = gIsNew3ds && R_SUCCEEDED(irrstInit());
	aptHook(&sAptCookie, onApt, nullptr);
	gRng.s = (u32)osGetTime() | 1;

	app::showLoading();

	while (aptMainLoop()) {
		hidScanInput();
		if (cstick) irrstScanInput();
		Input in{};
		in.down = hidKeysDown();
		in.held = hidKeysHeld();
		in.repeat = hidKeysDownRepeat();
		if (in.held & KEY_TOUCH) {
			touchPosition tp;
			hidTouchRead(&tp);
			in.touching = true;
			in.tx = tp.px;
			in.ty = tp.py;
		}
		// Stick slicing: the Circle Pad, plus the C-Stick on a New 3DS. A, L or R slices.
		circlePosition cp;
		hidCircleRead(&cp);
		float sx = cp.dx / 150.0f, sy = -cp.dy / 150.0f;
		if (cstick) {
			circlePosition cs;
			irrstCstickRead(&cs);
			sx += cs.dx / 150.0f;
			sy -= cs.dy / 150.0f;
		}
		in.stickX = sx < -1 ? -1 : (sx > 1 ? 1 : sx);
		in.stickY = sy < -1 ? -1 : (sy > 1 ? 1 : sy);
		in.stickSlice = (in.held & (KEY_A | KEY_L | KEY_R)) != 0;
		if (!app::frame(in)) break;
	}

	if (cstick) irrstExit();
	aptUnhook(&sAptCookie);
	app::shutdown();
	cfguExit();
	romfsExit();
	port::updateFinish();  // only now is the game's own file free to be replaced
	return 0;
}
