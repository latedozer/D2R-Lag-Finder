// A stand-in for "some other plugin" in the tests: functions that are slow on purpose.
#include <windows.h>
#include <cstdint>

namespace {
int64_t Now() {
	LARGE_INTEGER value;
	QueryPerformanceCounter(&value);
	return value.QuadPart;
}
}

extern "C" {

// Keeps a processor busy for the given time.
__declspec(dllexport) __attribute__((noinline)) uint64_t SlowInner(int ms) {
	LARGE_INTEGER frequency;
	QueryPerformanceFrequency(&frequency);
	const int64_t     until = Now() + frequency.QuadPart * ms / 1000;
	volatile uint64_t value = 1;
	while (Now() < until) {
		for (int i = 0; i < 2000; ++i) {
			value = value * 6364136223846793005ULL + 1442695040888963407ULL;
		}
	}
	return value;
}

__declspec(dllexport) __attribute__((noinline)) uint64_t SlowBurn(int ms) {
	volatile uint64_t result = SlowInner(ms);
	return result + 1;
}

// The loader's log function, as the host hands it over (a plugin's log call).
using LogFn = void (*)(const void* ctx, const char* message);
LogFn g_log = nullptr;

__declspec(dllexport) void SetLog(LogFn log) {
	g_log = log;
}

// Writes one log line through the loader (the host makes that line slow to store).
__declspec(dllexport) __attribute__((noinline)) uint64_t SlowLog(int) {
	if (g_log != nullptr) {
		g_log(nullptr, "slow_plugin: one line for the log");
	}
	volatile uint64_t done = 1;
	return done;
}

__declspec(dllexport) __attribute__((noinline)) uint64_t SlowWait(int ms) {
	Sleep(static_cast<DWORD>(ms));
	volatile uint64_t done = 1;
	return done;
}

}
