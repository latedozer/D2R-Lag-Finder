// Lag Finder: D2RLoader plugin that says where a lag spike came from.
//
// It changes nothing in the game: no hooks, no patches. It listens and it looks.
//
//  * Two heartbeats. The loader calls OnFrame once per drawn frame; a small job passed to the
//    game-update thread reports how long it waited to be run. Both only store a time stamp.
//  * One thread of its own, the watcher. It wakes every millisecond or two and compares the
//    clock with the heartbeats. When a frame (or game update) is overdue it looks at the
//    thread that should have produced it: pause it, copy where it is and the top of its
//    stack, let it go, then work out the call chain from the copy (lag_core.cpp).
//    Between "pause" and "let go" it touches nothing but its own fixed buffers, so it can
//    not end up waiting for something the paused thread holds.
//  * When the heartbeat returns and the gap was long enough, the samples become an entry in
//    spikes.log: which module's code was running, inside which plugin's call, the hottest
//    functions, and what else was busy.
//
// Everything is written under  <mod>\d2rloader\lag-finder\ .

#include <D2RLPlugin/api.h>

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <map>
#include <string>
#include <vector>

#include "lag_core.h"

namespace {

constexpr const char* kVersion        = "0.7.0";
constexpr size_t      kStackCopyBytes = 256 * 1024;
constexpr size_t      kMaxSamples     = 3000;

struct Config {
	bool enabled          = true;
	int  spikeMs          = 50;
	int  tickSpikeMs      = 120;
	bool traceStalls      = true;
	int  sampleMs         = 2;
	bool timeline         = true;
	bool hookMap          = true;
	bool ignoreBackground = true;
	bool unitCounts       = true;
	bool repairLayerFix   = false;
};

const D2RL::PluginContext*      g_ctx      = nullptr;
const D2RL::OverlayService*     g_overlay  = nullptr;
const D2RL::ThreadService*      g_threads  = nullptr;
const D2RL::DiagnosticsService* g_diag     = nullptr;
Config                          g_cfg;
double                          g_ticksPerMs = 1.0;
std::wstring                    g_outDir;
CRITICAL_SECTION                g_lock; // guards the few things two threads share as text
uintptr_t                       g_exeBase = 0;
HMODULE                         g_self    = nullptr;

int64_t Now() {
	LARGE_INTEGER value;
	QueryPerformanceCounter(&value);
	return value.QuadPart;
}
double Ms(int64_t ticks) {
	return static_cast<double>(ticks) / g_ticksPerMs;
}
int64_t Ticks(double ms) {
	return static_cast<int64_t>(ms * g_ticksPerMs);
}

// ---- the writer thread ----------------------------------------------------------------------
//
// Everything Lag Finder puts on the disk while the game runs (its log lines, spikes.log, the
// timeline, the summary ...) is handed to a thread of its own. Writing can wait on the disk for
// a long time: the loader stores every log line on the disk before its log call returns, and
// on a busy disk that took up to a second. The watcher must never wait for that, or it misses
// the stall that comes next.

struct WriteJob {
	bool         log = false; // a line for the plugin log, else a file
	std::wstring path;
	std::string  text;
	bool         append = false;
};

CRITICAL_SECTION      g_writeLock;
std::vector<WriteJob> g_writeQueue; // under g_writeLock
HANDLE                g_writeEvent = nullptr;
HANDLE                g_writer     = nullptr;
std::atomic<bool>     g_writerStop { false };
std::atomic<uint32_t> g_writeDropped { 0 };
constexpr size_t      kMaxQueuedWrites = 4000;

bool WriteFileText(const std::wstring& path, const std::string& text, bool append);

bool Queue(WriteJob&& job) {
	if (g_writer == nullptr) {
		return false;
	}
	EnterCriticalSection(&g_writeLock);
	const bool room = g_writeQueue.size() < kMaxQueuedWrites;
	if (room) {
		g_writeQueue.push_back(std::move(job));
	}
	LeaveCriticalSection(&g_writeLock);
	if (!room) {
		++g_writeDropped;
		return true;
	}
	SetEvent(g_writeEvent);
	return true;
}

// Writes a file now when there is no writer thread (while loading), else hands it over.
void SaveText(const std::wstring& path, const std::string& text, bool append) {
	if (!Queue(WriteJob { .log = false, .path = path, .text = text, .append = append })) {
		WriteFileText(path, text, append);
	}
}

DWORD WINAPI WriterMain(void*) {
	std::vector<WriteJob> jobs;
	for (;;) {
		WaitForSingleObject(g_writeEvent, 200);
		EnterCriticalSection(&g_writeLock);
		jobs.swap(g_writeQueue);
		LeaveCriticalSection(&g_writeLock);
		for (const WriteJob& job : jobs) {
			if (job.log) {
				const D2RL::PluginContext* ctx = g_ctx;
				if (ctx != nullptr) {
					ctx->LogInfo(job.text.c_str());
				}
			} else {
				WriteFileText(job.path, job.text, job.append);
			}
		}
		const bool done = jobs.empty() && g_writerStop.load();
		jobs.clear();
		if (done) {
			EnterCriticalSection(&g_writeLock);
			const bool empty = g_writeQueue.empty();
			LeaveCriticalSection(&g_writeLock);
			if (empty) {
				return 0;
			}
		}
	}
}

void LogF(const char* format, ...) {
	char    text[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	if (g_ctx != nullptr && !Queue(WriteJob { .log = true, .text = text })) {
		g_ctx->LogInfo(text);
	}
}

void Add(std::string& out, const char* format, ...) {
	char    text[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	out += text;
}

std::string Narrow(const wchar_t* text) {
	std::string out;
	if (text == nullptr) {
		return out;
	}
	const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
	if (size > 1) {
		out.resize(static_cast<size_t>(size - 1));
		WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
	}
	return out;
}

std::string Lower(std::string text) {
	for (char& c : text) {
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	}
	return text;
}

struct Locked {
	Locked() { EnterCriticalSection(&g_lock); }
	~Locked() { LeaveCriticalSection(&g_lock); }
};

bool SafeReadBytes(uintptr_t address, void* out, size_t size) {
	SIZE_T done = 0;
	return address > 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(address), out, size, &done) != 0 && done == size;
}

// ---- files -------------------------------------------------------------------------------

bool WriteFileText(const std::wstring& path, const std::string& text, bool append) {
	const HANDLE file = CreateFileW(path.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, append ? OPEN_ALWAYS : CREATE_ALWAYS,
	                                FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) {
		return false;
	}
	DWORD      written = 0;
	const bool ok      = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) != 0;
	CloseHandle(file);
	return ok;
}

// Local wall-clock time of a moment given as a counter value.
SYSTEMTIME WallClock(int64_t at) {
	FILETIME now {};
	GetSystemTimeAsFileTime(&now);
	ULARGE_INTEGER value;
	value.LowPart  = now.dwLowDateTime;
	value.HighPart = now.dwHighDateTime;
	value.QuadPart -= static_cast<ULONGLONG>(Ms(Now() - at) * 10000.0);
	FILETIME   then { value.LowPart, value.HighPart }, local {};
	SYSTEMTIME out {};
	FileTimeToLocalFileTime(&then, &local);
	FileTimeToSystemTime(&local, &out);
	return out;
}

std::string Stamp(int64_t at, bool date) {
	const SYSTEMTIME t = WallClock(at);
	char             text[64];
	if (date) {
		snprintf(text, sizeof(text), "%04d-%02d-%02d %02d:%02d:%02d.%03d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
	} else {
		snprintf(text, sizeof(text), "%02d:%02d:%02d", t.wHour, t.wMinute, t.wSecond);
	}
	return text;
}

std::string Span(double seconds) {
	char text[48];
	if (seconds < 60) {
		snprintf(text, sizeof(text), "%.1f s", seconds);
	} else if (seconds < 3600) {
		snprintf(text, sizeof(text), "%d min %d s", static_cast<int>(seconds) / 60, static_cast<int>(seconds) % 60);
	} else {
		snprintf(text, sizeof(text), "%d h %d min", static_cast<int>(seconds) / 3600, static_cast<int>(seconds) % 3600 / 60);
	}
	return text;
}

// ---- heartbeats (written by the game's threads, read by the watcher) -----------------------

struct Beat {
	int64_t at;
	int64_t value;
};

// One writer, one reader, no lock.
template <uint32_t N>
struct Ring {
	Beat                  items[N] {};
	std::atomic<uint32_t> head { 0 };
	uint32_t              tail = 0;

	void Push(const Beat& beat) {
		const uint32_t at = head.load(std::memory_order_relaxed);
		items[at % N]     = beat;
		head.store(at + 1, std::memory_order_release);
	}
	bool Pop(Beat& beat) {
		const uint32_t at = head.load(std::memory_order_acquire);
		if (tail == at) {
			return false;
		}
		if (at - tail > N) {
			tail = at - N;
		}
		beat = items[tail % N];
		++tail;
		return true;
	}
};

Ring<8192>            g_frames;                 // {when, time since the previous frame}
Ring<1024>            g_ticks;                  // {when, how long the game-update job waited}
std::atomic<int64_t>  g_frameStamp { 0 };       // when the latest frame arrived
std::atomic<uint32_t> g_frameTid { 0 };
std::atomic<int64_t>  g_tickQueued { 0 };       // when the pending game-update job was queued, 0 = none
std::atomic<uint32_t> g_tickTid { 0 };
int64_t               g_tickRetryAt = 0;        // frame thread only

std::atomic<bool>     g_inGame { false };
std::atomic<int32_t>  g_level { -1 };
std::atomic<int32_t>  g_act { -1 };
std::atomic<int64_t>  g_levelAt { 0 };
std::atomic<int64_t>  g_actAt { 0 };
std::atomic<int64_t>  g_joinedAt { 0 };
std::atomic<uint32_t> g_deaths { 0 };

std::atomic<int>  g_profileRequest { 0 };
std::atomic<bool> g_markRequest { false };
std::atomic<bool> g_hookRequest { false };
std::atomic<bool> g_notePending { false };
std::string       g_markText;    // under g_lock
std::string       g_note;        // under g_lock: text for the console, printed by the frame thread
std::string       g_summaryText; // under g_lock

std::atomic<bool> g_stop { false };
HANDLE            g_watcher    = nullptr;
DWORD             g_watcherTid = 0;

void Note(const std::string& text) {
	const Locked lock;
	g_note += text;
	g_notePending.store(true);
}

void __cdecl OnGameBeat(const D2RL::PluginContext*, void*) noexcept {
	const int64_t now    = Now();
	const int64_t queued = g_tickQueued.exchange(0);
	g_tickTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
	if (queued != 0) {
		g_ticks.Push({ now, now - queued });
	}
}

void HookOwnerStep();
std::atomic<int> g_hookStage { 0 }; // 0 idle, 1 the frame thread asks the loader about owners, 2 asked, 3 written

void __cdecl OnFrame(const D2RL::PluginContext*, const D2RL::Overlay::Frame*, void*) noexcept {
	const int64_t now  = Now();
	const int64_t last = g_frameStamp.exchange(now);
	g_frameTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
	if (last != 0) {
		g_frames.Push({ now, now - last });
	}
	if (g_threads != nullptr && g_inGame.load(std::memory_order_relaxed)) {
		const int64_t queued = g_tickQueued.load();
		if (queued == 0) {
			if (now >= g_tickRetryAt) {
				g_tickQueued.store(now);
				if (g_threads->runOnGameThread(g_ctx, OnGameBeat, nullptr) != D2RL::Threads::Result::Success) {
					g_tickQueued.store(0);
					g_tickRetryAt = now + Ticks(5000); // no local game (menus, or a remote TCP/IP game)
				}
			}
		} else if (now - queued > Ticks(5000)) {
			g_tickQueued.store(0); // the job was dropped (the game session changed)
		}
	}
	if (g_hookStage.load(std::memory_order_relaxed) == 1) {
		HookOwnerStep();
	}
	if (g_notePending.load(std::memory_order_relaxed) && TryEnterCriticalSection(&g_lock)) {
		std::string text;
		text.swap(g_note);
		g_notePending.store(false);
		LeaveCriticalSection(&g_lock);
		size_t from = 0;
		while (from < text.size()) {
			const size_t end = text.find('\n', from);
			g_ctx->WriteConsoleMessage(text.substr(from, end == std::string::npos ? std::string::npos : end - from).c_str());
			if (end == std::string::npos) {
				break;
			}
			from = end + 1;
		}
	}
}

// ---- modules (watcher thread only) ---------------------------------------------------------

lag::ModuleTable g_modules;
int64_t          g_modulesAt = 0;

bool RangeReadable(uint64_t base, uint64_t size) {
	uint64_t at = base;
	while (at < base + size) {
		MEMORY_BASIC_INFORMATION info {};
		if (VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info)) == 0) {
			return false;
		}
		if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0 || info.Protect == 0) {
			return false;
		}
		at = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
	}
	return true;
}

lag::Kind KindOf(uint64_t base, const std::string& name, const std::string& path) {
	if (base == g_exeBase) {
		return lag::Kind::Game;
	}
	if (base == reinterpret_cast<uint64_t>(g_self)) {
		return lag::Kind::Self;
	}
	for (const char* loader : { "d2rcore.dll", "d2r_loader.dll" }) {
		if (name == loader) {
			return lag::Kind::Loader;
		}
	}
	if (path.find("\\plugins\\") != std::string::npos || path.find("\\d2rloader\\") != std::string::npos) {
		return lag::Kind::Plugin;
	}
	for (const char* graphics : { "d3d12.dll", "d3d12core.dll", "dxgi.dll", "d3d11.dll", "d3d10core.dll", "d3d9.dll", "winevulkan.dll", "vulkan-1.dll", "nvngx_dlss.dll",
	                              "nvngx.dll", "_nvngx.dll", "dxilconv7.dll", "dxcompiler.dll", "d3dcompiler_47.dll", "opengl32.dll", "wined3d.dll", "amd_ags_x64.dll",
	                              "nvapi64.dll", "dcomp.dll", "amdxc64.dll", "atidxx64.dll", "openvr_api_dxvk.dll", "wineopenxr.dll" }) {
		if (name == graphics) {
			return lag::Kind::Graphics;
		}
	}
	if (path.find("\\windows\\") != std::string::npos) {
		return lag::Kind::System;
	}
	return lag::Kind::Other;
}

// The functions a plugin's log call lands in: the loader's logInfo, logWarn and logError, each
// followed through the jumps a thunk may start with, as the start of the function they reach.
std::vector<uint64_t> LogWriters(const lag::ModuleTable& table) {
	std::vector<uint64_t>   out;
	const D2RL::PluginApi*  api = g_ctx != nullptr ? g_ctx->GetApi() : nullptr;
	if (!D2RL::HasApi(api)) {
		return out;
	}
	for (const D2RL::LogFn fn : { api->logInfo, api->logWarn, api->logError }) {
		uint64_t at = reinterpret_cast<uint64_t>(fn);
		for (int hop = 0; hop < 3 && at != 0; ++hop) {
			uint8_t code[6] = {};
			if (!SafeReadBytes(at, code, sizeof(code))) {
				break;
			}
			int32_t rel = 0;
			if (code[0] == 0xE9) { // jmp rel32
				memcpy(&rel, code + 1, 4);
				at = at + 5 + static_cast<int64_t>(rel);
			} else if (code[0] == 0xFF && code[1] == 0x25) { // jmp [rip+disp32]
				memcpy(&rel, code + 2, 4);
				uint64_t target = 0;
				if (!SafeReadBytes(at + 6 + static_cast<int64_t>(rel), &target, sizeof(target))) {
					break;
				}
				at = target;
			} else {
				break;
			}
		}
		const lag::Module* module = table.Find(at);
		if (module == nullptr) {
			continue;
		}
		const uint32_t start = lag::FunctionStart(*module, static_cast<uint32_t>(at - module->base));
		const uint64_t entry = start != 0xFFFFFFFFU ? module->base + start : at;
		if (std::find(out.begin(), out.end(), entry) == out.end()) {
			out.push_back(entry);
		}
	}
	return out;
}

void RebuildModules() {
	HANDLE snapshot = INVALID_HANDLE_VALUE;
	for (int attempt = 0; attempt < 4 && snapshot == INVALID_HANDLE_VALUE; ++attempt) {
		snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
		if (snapshot == INVALID_HANDLE_VALUE && GetLastError() != ERROR_BAD_LENGTH) {
			break;
		}
	}
	g_modulesAt = Now();
	if (snapshot == INVALID_HANDLE_VALUE) {
		return;
	}
	lag::ModuleTable table;
	MODULEENTRY32W   entry {};
	entry.dwSize = sizeof(entry);
	for (BOOL more = Module32FirstW(snapshot, &entry); more != 0; more = Module32NextW(snapshot, &entry)) {
		lag::Module module;
		module.base = reinterpret_cast<uint64_t>(entry.modBaseAddr);
		module.size = entry.modBaseSize;
		module.mem  = entry.modBaseAddr;
		module.name = Narrow(entry.szModule);
		module.kind = KindOf(module.base, Lower(module.name), Lower(Narrow(entry.szExePath)));
		if (module.kind == lag::Kind::Game) {
			module.name = "D2R";
		}
		module.readable = RangeReadable(module.base, module.size);
		lag::AttachImage(module);
		table.list.push_back(std::move(module));
	}
	CloseHandle(snapshot);
	if (!table.list.empty()) {
		table.Sort();
		table.logWriters = LogWriters(table);
		g_modules.list.swap(table.list);
		g_modules.logWriters.swap(table.logWriters);
	}
}

// ---- threads (watcher thread only) -----------------------------------------------------------

struct ThreadRec {
	HANDLE        handle = nullptr;
	const NT_TIB* tib    = nullptr;
	bool          named  = false;
	std::string   name;
};

std::map<DWORD, ThreadRec> g_threadRecs;
std::vector<DWORD>         g_threadIds;
int64_t                    g_threadsAt = 0;

struct BasicInfo {
	LONG      exitStatus;
	void*     teb;
	void*     process;
	void*     thread;
	ULONG_PTR affinity;
	LONG      priority;
	LONG      basePriority;
};

ThreadRec* GetThread(DWORD tid) {
	if (tid == 0 || tid == g_watcherTid) {
		return nullptr;
	}
	const auto found = g_threadRecs.find(tid);
	if (found != g_threadRecs.end()) {
		return found->second.handle != nullptr ? &found->second : nullptr;
	}
	ThreadRec rec;
	rec.handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
	if (rec.handle != nullptr) {
		using QueryFn = LONG(WINAPI*)(HANDLE, int, void*, ULONG, ULONG*);
		static const auto query = reinterpret_cast<QueryFn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread")));
		BasicInfo         info {};
		if (query != nullptr && query(rec.handle, 0, &info, sizeof(info), nullptr) >= 0) {
			rec.tib = static_cast<const NT_TIB*>(info.teb);
		}
	}
	ThreadRec& stored = g_threadRecs[tid] = rec;
	return stored.handle != nullptr ? &stored : nullptr;
}

void RefreshThreads() {
	g_threadsAt           = Now();
	const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (snapshot == INVALID_HANDLE_VALUE) {
		return;
	}
	const DWORD        process = GetCurrentProcessId();
	std::vector<DWORD> ids;
	THREADENTRY32      entry {};
	entry.dwSize = sizeof(entry);
	for (BOOL more = Thread32First(snapshot, &entry); more != 0; more = Thread32Next(snapshot, &entry)) {
		if (entry.th32OwnerProcessID == process && entry.th32ThreadID != g_watcherTid) {
			ids.push_back(entry.th32ThreadID);
		}
	}
	CloseHandle(snapshot);
	std::sort(ids.begin(), ids.end());
	for (auto it = g_threadRecs.begin(); it != g_threadRecs.end();) {
		if (!std::binary_search(ids.begin(), ids.end(), it->first)) {
			if (it->second.handle != nullptr) {
				CloseHandle(it->second.handle);
			}
			it = g_threadRecs.erase(it);
		} else {
			++it;
		}
	}
	g_threadIds.swap(ids);
	for (const DWORD tid : g_threadIds) {
		GetThread(tid); // opened now, so the first stall does not pay for it
	}
}

// Processor time the thread has used so far, in 100 ns units (0 = unknown).
uint64_t CpuOf(DWORD tid, uint64_t* createdAt = nullptr) {
	ThreadRec* rec = GetThread(tid);
	FILETIME   created {}, exited {}, kernel {}, user {};
	if (rec == nullptr || GetThreadTimes(rec->handle, &created, &exited, &kernel, &user) == 0) {
		return 0;
	}
	if (createdAt != nullptr) {
		*createdAt = (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
	}
	return ((static_cast<uint64_t>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime) + ((static_cast<uint64_t>(user.dwHighDateTime) << 32) | user.dwLowDateTime);
}

// Processor time used since the earlier reading, in ms. Negative when it can not be told
// (no earlier reading, or the thread has ended).
double UsedSince(DWORD tid, uint64_t before) {
	const uint64_t now = CpuOf(tid);
	return before == 0 || now < before ? -1.0 : static_cast<double>(now - before) / 10000.0;
}

std::string ThreadLabel(DWORD tid) {
	ThreadRec* rec = GetThread(tid);
	if (rec != nullptr && !rec->named) {
		rec->named = true;
		using DescribeFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
		static const auto describe = reinterpret_cast<DescribeFn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
		PWSTR             text     = nullptr;
		if (describe != nullptr && describe(rec->handle, &text) >= 0 && text != nullptr) {
			rec->name = Narrow(text);
			LocalFree(text);
		}
	}
	char text[160];
	snprintf(text, sizeof(text), "%04lx", static_cast<unsigned long>(tid));
	std::string out = text;
	if (rec != nullptr && !rec->name.empty()) {
		out += " \"" + rec->name + "\"";
	}
	if (tid == g_frameTid.load()) {
		out += " (the frame thread)";
	} else if (tid == g_tickTid.load()) {
		out += " (the game update thread)";
	}
	return out;
}

// ---- one look at a thread ---------------------------------------------------------------

alignas(16) uint8_t g_stackCopy[kStackCopyBytes];

// A look normally takes a fraction of a millisecond. One that takes longer than this before
// the thread's registers can be read had to wait for the thread to come back from a system
// call: under Wine a thread can only be paused once it is back from one.
constexpr double kStuckLookMs = 1.0;

// Between SuspendThread and ResumeThread: no allocation, no logging, no lock.
// seenAt: when the thread's registers were read, the moment the sample shows.
bool Capture(ThreadRec& thread, lag::Sample& sample, int64_t* cost, int64_t* seenAt = nullptr) {
	alignas(16) CONTEXT context;
	memset(&context, 0, sizeof(context));
	context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	size_t        copied = 0;
	const int64_t before = Now();
	if (SuspendThread(thread.handle) == static_cast<DWORD>(-1)) {
		return false;
	}
	const BOOL    ok   = GetThreadContext(thread.handle, &context);
	const int64_t read = Now();
	if (ok != 0 && thread.tib != nullptr) {
		const uint64_t low = reinterpret_cast<uint64_t>(thread.tib->StackLimit), high = reinterpret_cast<uint64_t>(thread.tib->StackBase);
		if (context.Rsp >= low && context.Rsp < high && (context.Rsp & 7) == 0) {
			copied = static_cast<size_t>(std::min<uint64_t>(high - context.Rsp, kStackCopyBytes));
			memcpy(g_stackCopy, reinterpret_cast<const void*>(context.Rsp), copied);
		}
	}
	ResumeThread(thread.handle);
	const int64_t after = Now();
	if (seenAt != nullptr) {
		*seenAt = read;
	}
	if (ok == 0) {
		*cost += after - before;
		return false;
	}
	lag::Regs regs;
	regs.rip = context.Rip;
	regs.rsp = context.Rsp;
	const uint64_t values[16] = { context.Rax, context.Rcx, context.Rdx, context.Rbx, context.Rsp, context.Rbp, context.Rsi, context.Rdi,
		                          context.R8,  context.R9,  context.R10, context.R11, context.R12, context.R13, context.R14, context.R15 };
	memcpy(regs.gpr, values, sizeof(values));
	lag::Unwind(g_modules, regs, lag::StackCopy { context.Rsp, g_stackCopy, copied }, sample);

	// The wait before the registers could be read is the system call's time, not the
	// looking's, when the thread was in a system call: it was not running game code meanwhile
	// and would have been waiting for that call anyway.
	const double         waited = Ms(read - before);
	const lag::Module*   top    = sample.depth > 0 ? g_modules.Find(sample.pc[0]) : nullptr;
	const bool           stuck  = waited > kStuckLookMs && top != nullptr && top->kind == lag::Kind::System;
	sample.stuckMs              = stuck ? static_cast<float>(waited) : 0.0f;
	*cost += (after - before) - (stuck ? read - before : 0);
	return true;
}

// ---- totals (watcher thread only) -----------------------------------------------------------

struct Cause {
	int         count = 0;
	double      totalMs = 0, worstMs = 0;
	std::string note;
};

struct Totals {
	int64_t                      startedAt = 0;
	uint64_t                     frames = 0;
	double                       worstMs = 0;
	std::vector<uint32_t>        histogram = std::vector<uint32_t>(2001, 0); // half-millisecond steps, last = 1 s and more
	uint64_t                     playFrames = 0; // in a game, the 3 s after joining or changing act left out
	double                       playWorstMs = 0;
	std::vector<uint32_t>        playHistogram = std::vector<uint32_t>(2001, 0);
	int                          stalls = 0, tickStalls = 0, pauses = 0, background = 0;
	double                       stallMs = 0;
	std::map<std::string, Cause> causes;
	std::vector<std::string>     recent;
	double                       inGameSeconds = 0;
};

Totals  g_totals;
bool    g_summaryDirty = true;
double  g_recent[512] = {};
size_t  g_recentCount = 0;
double  g_typicalMs   = 0;
int64_t g_frameTrigger = 0;

struct Second {
	int    frames = 0, slow = 0;
	double sum = 0, worst = 0, tickWorst = 0;
};
Second      g_second;
std::string g_timelineBuffer;

struct DeathMark {
	int64_t  at;
	uint32_t deaths;
};
DeathMark g_deathMarks[4] = {};

double Percentile(const std::vector<uint32_t>& histogram, uint64_t frames, double share) {
	const uint64_t wanted = static_cast<uint64_t>(share * static_cast<double>(frames));
	uint64_t       seen   = 0;
	for (size_t i = 0; i < histogram.size(); ++i) {
		seen += histogram[i];
		if (seen >= wanted) {
			return (static_cast<double>(i) + 1) * 0.5;
		}
	}
	return 1000;
}

// In a game and past the first 3 s after joining it or changing act.
bool Playing(int64_t at) {
	const int64_t joined = g_joinedAt.load(), act = g_actAt.load();
	return g_inGame.load() && joined != 0 && Ms(at - joined) > 3000 && (act == 0 || Ms(at - act) > 3000);
}

std::string BuildSummary(int64_t now) {
	std::string out;
	Add(out, "Lag Finder %s - started %s, watching for %s (%s of it in a game)\n", kVersion, Stamp(g_totals.startedAt, true).c_str(),
	    Span(Ms(now - g_totals.startedAt) / 1000).c_str(), Span(g_totals.inGameSeconds).c_str());
	if (g_totals.frames == 0) {
		out += "no frames seen yet\n";
		return out;
	}
	const double all = Percentile(g_totals.histogram, g_totals.frames, 0.5);
	Add(out, "all frames (menus and loading included): %llu; typical %.1f ms (%.0f a second); 95%% under %.1f ms; 99%% under %.1f ms; 99.9%% under %.1f ms; worst %.0f ms\n",
	    static_cast<unsigned long long>(g_totals.frames), all, 1000.0 / all, Percentile(g_totals.histogram, g_totals.frames, 0.95),
	    Percentile(g_totals.histogram, g_totals.frames, 0.99), Percentile(g_totals.histogram, g_totals.frames, 0.999), g_totals.worstMs);
	if (g_totals.playFrames > 0) {
		const double play = Percentile(g_totals.playHistogram, g_totals.playFrames, 0.5);
		Add(out, "while playing (in a game, loading left out):    %llu; typical %.1f ms (%.0f a second); 95%% under %.1f ms; 99%% under %.1f ms; 99.9%% under %.1f ms; worst %.0f ms\n",
		    static_cast<unsigned long long>(g_totals.playFrames), play, 1000.0 / play, Percentile(g_totals.playHistogram, g_totals.playFrames, 0.95),
		    Percentile(g_totals.playHistogram, g_totals.playFrames, 0.99), Percentile(g_totals.playHistogram, g_totals.playFrames, 0.999), g_totals.playWorstMs);
	}
	Add(out, "stalls (a frame of %d ms or more): %d, adding up to %.0f ms\n", g_cfg.spikeMs, g_totals.stalls, g_totals.stallMs);
	if (!g_totals.causes.empty()) {
		std::vector<std::pair<std::string, Cause>> causes(g_totals.causes.begin(), g_totals.causes.end());
		std::stable_sort(causes.begin(), causes.end(), [](const auto& a, const auto& b) { return a.second.totalMs > b.second.totalMs; });
		out += "   by main cause:\n";
		for (const auto& cause : causes) {
			std::string label = cause.first;
			if (!cause.second.note.empty()) {
				label += " (" + cause.second.note + ")";
			}
			Add(out, "   %4dx  %-52s total %.0f ms, worst %.0f ms\n", cause.second.count, label.c_str(), cause.second.totalMs, cause.second.worstMs);
		}
	}
	Add(out, "game update stalls (an update %d ms or more late): %d\n", g_cfg.tickSpikeMs, g_totals.tickStalls);
	if (g_totals.pauses > 0) {
		Add(out, "long pauses (10 s or more; not counted as stalls): %d\n", g_totals.pauses);
	}
	if (g_totals.background > 0) {
		Add(out, "slow frames ignored because the game was not the window in front: %d\n", g_totals.background);
	}
	if (!g_totals.recent.empty()) {
		out += "latest:\n";
		for (const std::string& line : g_totals.recent) {
			out += "   " + line + "\n";
		}
	}
	out += "details: spikes.log in the lag-finder folder\n";
	return out;
}

void PublishSummary(int64_t now, bool toFile) {
	const std::string text = BuildSummary(now);
	{
		const Locked lock;
		g_summaryText = text;
	}
	if (toFile) {
		SaveText(g_outDir + L"\\summary.txt", text, false);
		g_summaryDirty = false;
	}
}

// ---- where the player is -------------------------------------------------------------------

bool g_focus   = true;
int64_t g_focusAt = 0;

bool InFront(int64_t now) {
	if (g_focusAt != 0 && now - g_focusAt < Ticks(250)) {
		return g_focus;
	}
	g_focusAt        = now;
	const HWND front = GetForegroundWindow();
	DWORD      owner = 0;
	if (front != nullptr) {
		GetWindowThreadProcessId(front, &owner);
	}
	g_focus = front == nullptr || owner == 0 || owner == GetCurrentProcessId();
	return g_focus;
}

// The client's unit table, found in the game's code (watcher thread, once). Its address is read
// from the game's own "for every unit of type N" functions, so it does not depend on the build.
lag::UnitTable g_units;
bool           g_unitsLooked = false;

void FindUnitTable() {
	g_unitsLooked     = true;
	const auto* dos   = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_exeBase);
	const auto* nt    = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_exeBase + static_cast<uintptr_t>(dos->e_lfanew));
	const auto* sec   = IMAGE_FIRST_SECTION(nt);
	const int64_t at  = Now();
	std::vector<lag::UnitWalker> walkers;
	for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
		if ((sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) {
			continue;
		}
		uintptr_t       address = g_exeBase + sec[i].VirtualAddress;
		const uintptr_t end     = address + sec[i].Misc.VirtualSize;
		// only what can be read: committed, not a guard page, not no-access
		while (address < end) {
			MEMORY_BASIC_INFORMATION info {};
			if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0) {
				break;
			}
			const uintptr_t regionEnd = std::min<uintptr_t>(end, reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize);
			const bool      readable  = info.State == MEM_COMMIT && (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) == 0 && info.Protect != PAGE_EXECUTE;
			if (readable && regionEnd > address) {
				lag::FindUnitWalkers(reinterpret_cast<const uint8_t*>(address), regionEnd - address, static_cast<uint32_t>(address - g_exeBase), walkers);
			}
			address = regionEnd;
		}
	}
	g_units = lag::PickUnitTable(walkers);
	if (g_units.rva != 0) {
		LogF("unit counts: the client's unit table is at D2R+0x%x (found from %d of the game's unit walkers in %.0f ms)", g_units.rva, g_units.seen, Ms(Now() - at));
	} else {
		LogF("unit counts: off - the game's unit walker functions were not found (%u candidates); stalls are listed without monster counts",
		     static_cast<unsigned>(walkers.size()));
	}
}

// Counts from the client's unit table.
std::string UnitCounts() {
	if (!g_cfg.unitCounts || g_units.rva == 0 || !g_inGame.load()) {
		return "";
	}
	const size_t bodySize = std::max<size_t>(16, g_units.next + 8);
	int monsters = 0, corpses = 0, missiles = 0, ground = 0;
	for (const int type : { 1, 3, 4 }) {
		uintptr_t buckets[128] = {};
		if (!SafeReadBytes(g_exeBase + g_units.rva + static_cast<uintptr_t>(type) * 0x400, buckets, sizeof(buckets))) {
			return "";
		}
		int guard = 0;
		for (int bucket = 0; bucket < 128; ++bucket) {
			uintptr_t unit = buckets[bucket];
			while (unit != 0 && guard < 8192) {
				uint8_t body[0x1000 + 8] = {};
				if (!SafeReadBytes(unit, body, bodySize)) {
					break;
				}
				uint32_t header[4];
				memcpy(header, body, sizeof(header));
				if (header[0] != static_cast<uint32_t>(type)) {
					break;
				}
				++guard;
				if (type == 1) {
					(header[3] == 0 || header[3] == 12) ? ++corpses : ++monsters; // modes 0 and 12: dying, dead
				} else if (type == 3) {
					++missiles;
				} else if (header[3] == 3 || header[3] == 5) {
					++ground; // item modes 3 and 5: on the ground, dropping
				}
				memcpy(&unit, body + g_units.next, sizeof(unit));
			}
		}
	}
	char text[160];
	snprintf(text, sizeof(text), "%d monsters (+%d dead or dying), %d missiles, %d items on the ground", monsters, corpses, missiles, ground);
	return text;
}

std::string WhereLine(int64_t began, bool* loading) {
	std::string out;
	*loading = false;
	if (!g_inGame.load()) {
		*loading = true;
		return "not in a game (menus or a loading screen)";
	}
	const int64_t joined = g_joinedAt.load(), levelAt = g_levelAt.load(), actAt = g_actAt.load();
	Add(out, "act %d, level %d", g_act.load() + 1, g_level.load());
	if (levelAt != 0) {
		const double ago = Ms(began - levelAt) / 1000;
		if (ago >= 0) {
			Add(out, ", entered %s before", Span(ago).c_str());
		} else {
			out += ", entered during it";
		}
	}
	if (joined != 0) {
		Add(out, "; in this game for %s", Span(std::max(0.0, Ms(began - joined) / 1000)).c_str());
		if (Ms(began - joined) < 3000) {
			*loading = true;
		}
	}
	if (actAt != 0 && Ms(began - actAt) < 3000) {
		*loading = true;
	}
	return out;
}

// ---- a stall being watched (watcher thread only) --------------------------------------------

struct Channel {
	const char*              what = "";
	bool                     active = false, paused = false, ignored = false;
	int64_t                  began = 0, triggered = 0, nextSample = 0, endSeen = 0;
	DWORD                    tid = 0;
	uint64_t                 cpuAtTrigger = 0;
	int64_t                  traceCost = 0;
	int64_t                  lastSeen  = 0; // when the latest look saw the thread
	std::vector<lag::Sample> samples;
};

Channel g_frame { .what = "FRAME" };
Channel g_tick { .what = "GAME UPDATE" };

// The other threads of the process while a stall is being watched.
struct Busy {
	bool                                      armed = false, picked = false;
	int64_t                                   at = 0;
	uint64_t                                  wall = 0; // system time when the watch began
	int                                       step = 0;
	std::map<DWORD, uint64_t>                 cpu;
	std::vector<DWORD>                        picks;
	std::map<DWORD, std::vector<lag::Sample>> samples;
	int64_t                                   cost = 0;
	uint64_t                                  sysIdle = 0, sysTotal = 0; // GetSystemTimes when the watch began (0: unknown)
	int                                       early = 0;                 // picks made from the time before the stall
};
Busy g_busy;

// Processor time of every thread, read every 100 ms outside stalls, so a stall can name the
// threads that were busy just before it began (their work is often what the frame waits for).
struct Roll {
	int64_t                   at[3] = {};
	std::map<DWORD, uint64_t> cpu[3];
	int                       newest = -1;
};
Roll g_roll;

void RollStep(int64_t now) {
	if (g_frame.active || g_tick.active) {
		return;
	}
	if (g_roll.newest >= 0 && now - g_roll.at[g_roll.newest] < Ticks(100)) {
		return;
	}
	const int slot   = (g_roll.newest + 1) % 3;
	g_roll.at[slot]  = now;
	auto& readings   = g_roll.cpu[slot];
	readings.clear();
	for (const DWORD tid : g_threadIds) {
		readings[tid] = CpuOf(tid);
	}
	g_roll.newest = slot;
}

bool SystemTimes(uint64_t& idle, uint64_t& total) {
	FILETIME i {}, k {}, u {};
	if (GetSystemTimes(&i, &k, &u) == 0) {
		return false;
	}
	const auto v = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
	idle         = v(i);
	total        = v(k) + v(u); // kernel time includes idle time
	return total != 0;
}

void AddPick(DWORD tid) {
	if (g_busy.picks.size() >= 4 || std::find(g_busy.picks.begin(), g_busy.picks.end(), tid) != g_busy.picks.end()) {
		return;
	}
	g_busy.picks.push_back(tid);
	g_busy.samples[tid].reserve(128);
}

int g_stallNumber = 0;
int g_logged      = 0;
int64_t g_logWindow = 0;

void ResetChannel(Channel& channel) {
	channel.active = channel.paused = channel.ignored = false;
	channel.endSeen                                   = 0;
	channel.samples.clear();
	channel.traceCost = 0;
	if (!g_frame.active && !g_tick.active) {
		g_busy = Busy {};
	}
}

void BeginChannel(Channel& channel, int64_t began, int64_t now, DWORD tid) {
	channel.active     = true;
	channel.began      = began;
	channel.triggered  = now;
	channel.nextSample = now;
	channel.lastSeen   = now;
	channel.tid        = tid;
	channel.ignored    = g_cfg.ignoreBackground && !InFront(now);
	channel.samples.reserve(256);
	channel.cpuAtTrigger = CpuOf(tid);
	if (!channel.ignored && !g_busy.armed) {
		FILETIME wall {};
		GetSystemTimeAsFileTime(&wall);
		g_busy.armed = true;
		g_busy.at    = now;
		g_busy.wall  = (static_cast<uint64_t>(wall.dwHighDateTime) << 32) | wall.dwLowDateTime;
		for (const DWORD other : g_threadIds) {
			g_busy.cpu[other] = CpuOf(other);
		}
		SystemTimes(g_busy.sysIdle, g_busy.sysTotal);
		// Threads busy for most of the last 100-300 ms: looked at from the start of the watch,
		// so a stall that is over in 30 ms still shows what they were doing.
		const int oldest = g_roll.newest < 0 ? -1 : (g_roll.newest + 1) % 3;
		const int from   = oldest >= 0 && g_roll.at[oldest] != 0 ? oldest : g_roll.newest;
		if (from >= 0) {
			const double                          span = Ms(now - g_roll.at[from]);
			std::vector<std::pair<double, DWORD>> hot;
			for (const auto& [other, before] : g_roll.cpu[from]) {
				const auto current = g_busy.cpu.find(other);
				if (other == tid || other == g_frame.tid || other == g_tick.tid || before == 0 || current == g_busy.cpu.end() || current->second < before) {
					continue;
				}
				const double ms = static_cast<double>(current->second - before) / 10000.0;
				if (span >= 50 && ms >= span * 0.4) {
					hot.push_back({ ms, other });
				}
			}
			std::sort(hot.rbegin(), hot.rend());
			for (size_t i = 0; i < hot.size() && i < 2; ++i) {
				AddPick(hot[i].second);
			}
			g_busy.early = static_cast<int>(g_busy.picks.size());
		}
	}
}

void BusyStep(int64_t now) {
	if (!g_busy.armed) {
		return;
	}
	if (!g_busy.picked && Ms(now - g_busy.at) >= 30) {
		// Processor time is counted in steps of 10 ms, so wait for a few of them.
		const double elapsed = Ms(now - g_busy.at);
		g_busy.picked = true;
		std::vector<std::pair<double, DWORD>> used;
		// Is a stalled thread idle, that is, held up by something else? Only then is the list
		// of threads read again (it costs a few ms), to catch threads started since.
		bool heldUp = false;
		for (const Channel* channel : { &g_frame, &g_tick }) {
			if (channel->active && !channel->ignored) {
				const double own = UsedSince(channel->tid, channel->cpuAtTrigger);
				heldUp           = heldUp || (own >= 0 && own < Ms(now - channel->triggered) * 0.5);
			}
		}
		if (heldUp) {
			RefreshThreads();
		}
		FILETIME wallNow {};
		GetSystemTimeAsFileTime(&wallNow);
		const uint64_t nowWall = (static_cast<uint64_t>(wallNow.dwHighDateTime) << 32) | wallNow.dwLowDateTime;
		std::vector<DWORD> fresh;
		for (const DWORD tid : g_threadIds) {
			if (!heldUp || g_busy.cpu.find(tid) != g_busy.cpu.end()) {
				continue;
			}
			uint64_t       created = 0;
			const uint64_t total   = CpuOf(tid, &created);
			if (created == 0) {
				continue;
			}
			if (created >= g_busy.wall) {
				g_busy.cpu[tid] = 1; // started during the watch: everything it used counts
				continue;
			}
			// Started shortly before the watch: counted from now on, and looked at if it has
			// been busy for most of its short life.
			fresh.push_back(tid);
			const double life = static_cast<double>(nowWall - created) / 10000.0;
			if (life > 0 && life < 15000 && static_cast<double>(total) / 10000.0 >= life * 0.4) {
				used.push_back({ static_cast<double>(total) / 10000.0, tid });
			}
			g_busy.cpu[tid] = std::max<uint64_t>(total, 1);
		}
		for (const auto& [tid, before] : g_busy.cpu) {
			if (std::find(fresh.begin(), fresh.end(), tid) != fresh.end()) {
				continue;
			}
			if (tid == g_frame.tid || tid == g_tick.tid || before == 0) {
				continue;
			}
			const double ms = UsedSince(tid, before);
			if (ms >= elapsed * 0.4) {
				used.push_back({ ms, tid });
			}
		}
		std::sort(used.rbegin(), used.rend());
		for (size_t i = 0; i < used.size() && i < 3; ++i) {
			AddPick(used[i].second);
		}
		return;
	}
	if (++g_busy.step % 3 != 0) {
		return;
	}
	for (const DWORD tid : g_busy.picks) {
		ThreadRec*  thread = GetThread(tid);
		lag::Sample sample;
		auto&       samples = g_busy.samples[tid];
		if (thread != nullptr && samples.size() < kMaxSamples && Capture(*thread, sample, &g_busy.cost)) {
			samples.push_back(sample);
		}
	}
}

void SampleIfDue(int64_t now) {
	bool sampled = false;
	for (Channel* channel : { &g_frame, &g_tick }) {
		if (!channel->active || channel->paused || channel->ignored || channel->endSeen != 0 || now < channel->nextSample) {
			continue;
		}
		if (channel == &g_frame && g_frameStamp.load() != channel->began) {
			continue; // the frame has arrived; the next drain closes this
		}
		ThreadRec*  thread = GetThread(channel->tid);
		lag::Sample sample;
		int64_t     seenAt = 0;
		if (thread != nullptr && channel->samples.size() < kMaxSamples && Capture(*thread, sample, &channel->traceCost, &seenAt)) {
			// The look stands for the time since the one before it (since the watch began, for
			// the first): a look that waited 400 ms for a system call covers those 400 ms.
			sample.weight     = static_cast<float>(std::max(0.05, Ms(seenAt - channel->lastSeen)));
			channel->lastSeen = seenAt;
			channel->samples.push_back(sample);
		}
		// After a look that had to wait, "now" is out of date.
		const int64_t after   = Now();
		const double  elapsed = Ms(after - channel->triggered);
		channel->nextSample   = after + Ticks(elapsed < 200 ? g_cfg.sampleMs : elapsed < 1000 ? std::max(5, g_cfg.sampleMs) : 20);
		sampled              = true;
	}
	if (sampled) {
		BusyStep(now);
	}
}

void AppendSpike(const std::string& text) {
	SaveText(g_outDir + L"\\spikes.log", text, true);
}

void FinishChannel(Channel& channel, int64_t duration, int64_t endAt, double thresholdMs) {
	const double ms = Ms(duration);
	if (channel.ignored && channel.active) {
		if (ms >= thresholdMs) {
			++g_totals.background;
			g_summaryDirty = true;
		}
		ResetChannel(channel);
		return;
	}
	if (ms < thresholdMs) {
		ResetChannel(channel);
		return;
	}
	const bool    traced  = channel.active;
	const bool    isFrame = &channel == &g_frame;
	const bool    pause   = ms >= 10000;
	const int64_t began   = traced ? channel.began : endAt - duration;

	// Samples that fall outside every known module: a library may have been loaded since.
	bool unknown = false;
	for (const lag::Sample& sample : channel.samples) {
		unknown = unknown || (sample.depth > 0 && g_modules.Find(sample.pc[0]) == nullptr);
	}
	if (unknown && Ms(Now() - g_modulesAt) > 2000) {
		RebuildModules();
	}

	bool        loading = false;
	std::string where   = WhereLine(began, &loading);
	std::string units   = UnitCounts();
	uint32_t    deaths  = 0;
	{
		const uint32_t total = g_deaths.load();
		DeathMark      mark {}; // the latest one-second mark from before the stall
		for (const DeathMark& candidate : g_deathMarks) {
			if (candidate.at != 0 && candidate.at <= began && candidate.at > mark.at) {
				mark = candidate;
			}
		}
		deaths = mark.at != 0 ? total - mark.deaths : 0;
	}

	lag::Blame  blame;
	std::string body;
	std::string headline;
	double      cpuShare = -1;
	if (traced && !channel.samples.empty()) {
		const double watched = Ms(endAt - channel.triggered);
		const double cpuMs   = UsedSince(channel.tid, channel.cpuAtTrigger);
		cpuShare             = watched > 0 && cpuMs >= 0 ? std::min(1.0, cpuMs / watched) : -1;
		Add(body, "  watched the last %.0f ms of it: %u samples of thread %s", watched, static_cast<unsigned>(channel.samples.size()), ThreadLabel(channel.tid).c_str());
		if (cpuShare >= 0) {
			Add(body, "; the thread used the processor for %.0f ms of that", cpuMs);
		}
		Add(body, " (looking held it up for %.1f ms)\n", Ms(channel.traceCost));
		int    stuckLooks = 0;
		double stuckMs = 0, longestStuck = 0;
		for (const lag::Sample& sample : channel.samples) {
			if (sample.stuckMs > 0) {
				++stuckLooks;
				stuckMs += sample.stuckMs;
				longestStuck = std::max(longestStuck, static_cast<double>(sample.stuckMs));
			}
		}
		if (stuckLooks > 0) {
			Add(body,
			    "  %d look%s had to wait %.0f ms in all (the longest %.0f ms) for the thread to come back from a system call, because a thread can not be paused inside "
			    "one. That time was spent in the call, so it is not counted as the looking's, and each such look stands for the time it waited.\n",
			    stuckLooks, stuckLooks == 1 ? "" : "s", stuckMs, longestStuck);
		}
		body += lag::DescribeSamples(g_modules, channel.samples.data(), channel.samples.size(), "  ", &blame);

		// what else was busy
		std::vector<std::pair<double, DWORD>> used;
		std::vector<DWORD>                    ended;
		const double                          span = Ms(endAt - g_busy.at);
		double                                allMs = 0;
		int                                   allThreads = 0;
		for (const auto& [tid, before] : g_busy.cpu) {
			if (tid == channel.tid || before == 0) {
				continue;
			}
			const double otherMs = UsedSince(tid, before);
			if (otherMs > 0) {
				allMs += otherMs;
				++allThreads;
			}
			const auto   looked  = g_busy.samples.find(tid);
			if (otherMs < 0 && looked != g_busy.samples.end() && looked->second.size() >= 3) {
				ended.push_back(tid);
			} else if (span > 0 && otherMs >= span * 0.1) {
				used.push_back({ otherMs, tid });
			}
		}
		std::sort(used.rbegin(), used.rend());
		if (!used.empty() || !ended.empty()) {
			Add(body, "  other threads using the processor meanwhile (%.0f ms watched):\n", span);
			for (size_t i = 0; i < used.size() && i < 5; ++i) {
				Add(body, "     %-44s %.0f ms\n", ThreadLabel(used[i].second).c_str(), used[i].first);
			}
			for (const DWORD tid : ended) {
				Add(body, "     %-44s busy, and ended before the stall did\n", ThreadLabel(tid).c_str());
			}
		}
		// The load: is the frame thread short of a processor? Times are counted in 10 ms steps
		// under Wine, so this is only said for stalls watched long enough.
		uint64_t idleNow = 0, totalNow = 0;
		if (span >= 25 && g_busy.sysTotal != 0 && SystemTimes(idleNow, totalNow) && totalNow > g_busy.sysTotal) {
			SYSTEM_INFO info {};
			GetSystemInfo(&info);
			const double cpus  = std::max<DWORD>(1, info.dwNumberOfProcessors);
			const double total = static_cast<double>(totalNow - g_busy.sysTotal);
			const double busy  = std::clamp(1.0 - static_cast<double>(idleNow - g_busy.sysIdle) / total, 0.0, 1.0);
			if (allThreads > 0) {
				Add(body, "  processor load meanwhile (%.0f ms): %d other thread%s of the game used %.0f ms (%.1f processors' worth); the whole computer was %.0f%% busy (%.1f of %.0f "
				          "logical processors)\n",
				    span, allThreads, allThreads == 1 ? "" : "s", allMs, allMs / span, busy * 100, busy * cpus, cpus);
			} else {
				Add(body, "  processor load meanwhile (%.0f ms): no other thread of the game used measurable time; the whole computer was %.0f%% busy (%.1f of %.0f logical processors)\n",
				    span, busy * 100, busy * cpus, cpus);
			}
			if (cpuShare >= 0 && cpuShare < 0.6 && watched >= 60 && busy > 0.85) {
				Add(body, "  the frame thread got a processor for only %.0f%% of the time while the computer was nearly fully busy: it was held up by other work, not by its own\n",
				    cpuShare * 100);
			}
		}
		if (g_busy.early > 0) {
			Add(body, "  looked at from the start: %d thread%s busy just before the stall began\n", g_busy.early, g_busy.early == 1 ? "" : "s");
		}
		lag::Blame  workerBlame;
		std::string workerName;
		size_t      workerSamples = 0;
		for (const auto& [tid, samples] : g_busy.samples) {
			if (samples.size() >= 3) {
				Add(body, "  thread %s, %u samples:\n", ThreadLabel(tid).c_str(), static_cast<unsigned>(samples.size()));
				lag::Blame blameOf;
				body += lag::DescribeSamples(g_modules, samples.data(), samples.size(), "     ", &blameOf);
				if (samples.size() > workerSamples && blameOf.waiting < 0.5) {
					workerSamples = samples.size();
					workerBlame   = blameOf;
					workerName    = ThreadLabel(tid);
				}
			}
		}

		char text[300];
		if (!blame.disk.empty()) {
			headline = blame.disk; // waiting for the disk is waiting, but it has a name
		} else if (cpuShare >= 0 && cpuShare < 0.3) {
			snprintf(text, sizeof(text), "the thread was mostly waiting, in %s (%s)", blame.label.c_str(), blame.kindNote.c_str());
			blame.label += ", waiting";
			headline = text;
			if (!workerName.empty()) {
				snprintf(text, sizeof(text), "; meanwhile thread %s was running %s (%s)", workerName.c_str(), workerBlame.label.c_str(), workerBlame.kindNote.c_str());
				headline += text;
			}
		} else {
			snprintf(text, sizeof(text), "%s (%s), %.0f%% of the time", blame.label.c_str(), blame.kindNote.c_str(), blame.share * 100);
			headline = text;
		}
	} else {
		headline    = g_cfg.traceStalls ? "not traced (it was over before the watcher looked)" : "not traced (trace_stalls is off)";
		blame.label = "not traced";
	}

	std::string text;
	const char* kind = pause ? "PAUSE" : "STALL";
	Add(text, "[%s] %s %s %.0f ms", Stamp(began, true).c_str(), channel.what, kind, ms);
	if (isFrame) {
		Add(text, "   (typical frame %.1f ms)", g_typicalMs);
	} else {
		Add(text, "   (a game update waited this long; they normally run every 40 ms)");
	}
	if (!pause) {
		Add(text, "   #%d", ++g_stallNumber);
	}
	text += "\n";
	Add(text, "  main cause: %s\n", headline.c_str());
	Add(text, "  where: %s", where.c_str());
	if (!units.empty()) {
		Add(text, "; %s", units.c_str());
	}
	if (deaths > 0) {
		Add(text, "; %u monsters died just before or during it", deaths);
	}
	text += "\n";
	if (pause) {
		text += "  10 s or more: a loading screen, or the game was not being drawn. Only the first 10 s were watched. Not counted as a stall.\n";
	}
	text += body;
	text += "\n";
	AppendSpike(text);

	// totals
	char line[400];
	snprintf(line, sizeof(line), "[%s] %s %s %.0f ms - %s", Stamp(began, false).c_str(), channel.what, kind, ms, headline.c_str());
	g_totals.recent.push_back(line);
	if (g_totals.recent.size() > 8) {
		g_totals.recent.erase(g_totals.recent.begin());
	}
	if (pause) {
		++g_totals.pauses;
	} else {
		if (isFrame) {
			++g_totals.stalls;
			g_totals.stallMs += ms;
		} else {
			++g_totals.tickStalls;
		}
		std::string key = loading ? "loading (joining a game, changing act, menus)" : blame.label;
		if (!isFrame) {
			key = "game update: " + key;
		}
		Cause& cause = g_totals.causes[key];
		++cause.count;
		cause.totalMs += ms;
		cause.worstMs = std::max(cause.worstMs, ms);
		cause.note    = loading ? "" : blame.kindNote;
	}
	g_summaryDirty = true;

	// one line in the ordinary plugin log, at most five in any ten seconds
	const int64_t now = Now();
	if (Ms(now - g_logWindow) > 10000) {
		g_logWindow = now;
		g_logged    = 0;
	}
	if (++g_logged <= 5) {
		LogF("%s %s %.0f ms - %s%s", channel.what, kind, ms, headline.c_str(), g_logged == 5 ? " (more follow; see lag-finder\\spikes.log)" : "");
	}
	ResetChannel(channel);
}

void AddFrame(const Beat& beat) {
	const double ms = Ms(beat.value);
	if (ms >= 10000) {
		return; // not a frame time: the game was not being drawn
	}
	++g_totals.frames;
	g_totals.worstMs = std::max(g_totals.worstMs, ms);
	++g_totals.histogram[std::min<size_t>(static_cast<size_t>(ms * 2), g_totals.histogram.size() - 1)];
	if (Playing(beat.at - beat.value)) {
		++g_totals.playFrames;
		g_totals.playWorstMs = std::max(g_totals.playWorstMs, ms);
		++g_totals.playHistogram[std::min<size_t>(static_cast<size_t>(ms * 2), g_totals.playHistogram.size() - 1)];
	}
	g_recent[g_recentCount++ % 512] = ms;
	++g_second.frames;
	g_second.sum += ms;
	g_second.worst = std::max(g_second.worst, ms);
	if (ms >= g_cfg.spikeMs) {
		++g_second.slow;
	}
}

void DrainBeats() {
	Beat beat {};
	while (g_frames.Pop(beat)) {
		AddFrame(beat);
		if (g_frame.active) {
			if (beat.at > g_frame.began) {
				FinishChannel(g_frame, beat.at - g_frame.began, beat.at, g_cfg.spikeMs);
			}
		} else if (Ms(beat.value) >= g_cfg.spikeMs && g_totals.frames > 30) {
			if (g_cfg.ignoreBackground && !InFront(beat.at)) {
				++g_totals.background;
			} else {
				FinishChannel(g_frame, beat.value, beat.at, g_cfg.spikeMs);
			}
		}
	}
	while (g_ticks.Pop(beat)) {
		g_second.tickWorst = std::max(g_second.tickWorst, Ms(beat.value));
		if (g_tick.active) {
			FinishChannel(g_tick, beat.value, beat.at, g_cfg.tickSpikeMs);
		} else if (Ms(beat.value) >= g_cfg.tickSpikeMs && g_tickTid.load() != g_frameTid.load()) {
			if (!(g_cfg.ignoreBackground && !InFront(beat.at))) {
				FinishChannel(g_tick, beat.value, beat.at, g_cfg.tickSpikeMs);
			}
		}
	}
}

void Detect(int64_t now) {
	if (!g_cfg.traceStalls) {
		return;
	}
	const int64_t stamp = g_frameStamp.load();
	if (!g_frame.active && stamp != 0 && g_totals.frames > 30 && now - stamp > g_frameTrigger) {
		BeginChannel(g_frame, stamp, now, g_frameTid.load());
	}
	if (g_frame.active && !g_frame.paused && now - g_frame.began > Ticks(10000)) {
		g_frame.paused = true;
	}
	const int64_t queued  = g_tickQueued.load();
	const DWORD   tickTid = g_tickTid.load();
	if (!g_tick.active && queued != 0 && tickTid != 0 && tickTid != g_frameTid.load() && now - queued > Ticks(g_cfg.tickSpikeMs / 2.0)) {
		BeginChannel(g_tick, queued, now, tickTid);
	}
	if (g_tick.active && queued != g_tick.began) {
		// The job ran (its beat is closed by the next drain) or was dropped (nothing comes).
		if (g_tick.endSeen == 0) {
			g_tick.endSeen = now;
		} else if (Ms(now - g_tick.endSeen) > 100) {
			ResetChannel(g_tick);
		}
	}
}

// ---- steady sampling on request ("lag profile") ---------------------------------------------

struct Profile {
	bool                                      active = false, picked = false;
	int64_t                                   began = 0, until = 0, nextSample = 0, cost = 0;
	std::vector<DWORD>                        tids;
	std::map<DWORD, uint64_t>                 cpu;
	std::map<DWORD, std::vector<lag::Sample>> samples;
};
Profile g_profile;

void ProfileStep(int64_t now) {
	const int request = g_profileRequest.exchange(0);
	if (request > 0 && !g_profile.active) {
		g_profile        = Profile {};
		g_profile.active = true;
		g_profile.began  = now;
		g_profile.until  = now + Ticks(request * 1000.0);
		RefreshThreads();
		for (const DWORD tid : g_threadIds) {
			g_profile.cpu[tid] = CpuOf(tid);
		}
		for (const DWORD tid : { static_cast<DWORD>(g_frameTid.load()), static_cast<DWORD>(g_tickTid.load()) }) {
			if (tid != 0 && std::find(g_profile.tids.begin(), g_profile.tids.end(), tid) == g_profile.tids.end()) {
				g_profile.tids.push_back(tid);
			}
		}
	}
	if (!g_profile.active) {
		return;
	}
	if (!g_profile.picked && Ms(now - g_profile.began) >= 1000) {
		g_profile.picked = true;
		std::vector<std::pair<double, DWORD>> used;
		for (const auto& [tid, before] : g_profile.cpu) {
			const double ms = UsedSince(tid, before);
			if (ms >= 150 && std::find(g_profile.tids.begin(), g_profile.tids.end(), tid) == g_profile.tids.end()) {
				used.push_back({ ms, tid });
			}
		}
		std::sort(used.rbegin(), used.rend());
		for (size_t i = 0; i < used.size() && i < 4; ++i) {
			g_profile.tids.push_back(used[i].second);
		}
	}
	if (now >= g_profile.nextSample && now < g_profile.until) {
		g_profile.nextSample = now + Ticks(5);
		for (const DWORD tid : g_profile.tids) {
			ThreadRec*  thread = GetThread(tid);
			lag::Sample sample;
			auto&       samples = g_profile.samples[tid];
			if (thread != nullptr && samples.size() < 100000 && Capture(*thread, sample, &g_profile.cost)) {
				samples.push_back(sample);
			}
		}
	}
	if (now < g_profile.until) {
		return;
	}
	const double seconds = Ms(now - g_profile.began) / 1000;
	std::string  text;
	Add(text, "Lag Finder %s - where the time goes, %s to %s (%.0f s)\n", kVersion, Stamp(g_profile.began, true).c_str(), Stamp(now, false).c_str(), seconds);
	bool loading = false;
	Add(text, "where: %s\n", WhereLine(now, &loading).c_str());
	const std::string units = UnitCounts();
	if (!units.empty()) {
		Add(text, "at the end: %s\n", units.c_str());
	}
	Add(text, "typical frame %.1f ms. Looking at the threads held them up for %.0f ms in all.\n\n", g_typicalMs, Ms(g_profile.cost));
	std::vector<std::pair<double, DWORD>> used;
	for (const auto& [tid, before] : g_profile.cpu) {
		const double ms = UsedSince(tid, before);
		if (ms >= seconds * 10) {
			used.push_back({ ms, tid });
		}
	}
	std::sort(used.rbegin(), used.rend());
	text += "processor use by thread (100% = one processor core busy the whole time):\n";
	for (const auto& [ms, tid] : used) {
		Add(text, "   %3.0f%%  %s\n", ms / (seconds * 10), ThreadLabel(tid).c_str());
	}
	for (const DWORD tid : g_profile.tids) {
		const auto& samples = g_profile.samples[tid];
		if (samples.empty()) {
			continue;
		}
		Add(text, "\nthread %s, %u samples:\n", ThreadLabel(tid).c_str(), static_cast<unsigned>(samples.size()));
		text += lag::DescribeSamples(g_modules, samples.data(), samples.size(), "  ", nullptr);
	}
	const SYSTEMTIME t = WallClock(g_profile.began);
	wchar_t          name[80];
	swprintf(name, 80, L"\\profile-%04d%02d%02d-%02d%02d%02d.txt", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
	SaveText(g_outDir + name, text, false);
	LogF("profile of %.0f s written to lag-finder%s", seconds, Narrow(name).c_str());
	Note("Lag Finder: profile finished, written to lag-finder" + Narrow(name) + "\n");
	g_profile = Profile {};
}

// ---- hook map ------------------------------------------------------------------------------
// Every place where the game's code jumps out of the game: an inline hook (a plugin's or the
// loader's own). Found by reading the code; the loader is then asked who owns each one.

struct HookSite {
	uint32_t    rva = 0;
	uint8_t     live[8] = {};
	std::string from, to;
	int         state = -1, kind = 0;
	uint32_t    owners = 0;
	std::string owner;
};
std::vector<HookSite> g_hookSites; // under g_lock
size_t                g_hookNext = 0;

void HookOwnerStep() {
	if (!TryEnterCriticalSection(&g_lock)) {
		return;
	}
	for (int done = 0; g_hookNext < g_hookSites.size() && done < 6; ++done) {
		HookSite& site = g_hookSites[g_hookNext++];
		uint8_t   other[5];
		for (int i = 0; i < 5; ++i) {
			other[i] = static_cast<uint8_t>(~site.live[i]); // "expected" bytes that are certainly not there
		}
		const D2RL::Diagnostics::HookQuery query {
			.structSize   = D2RL::Diagnostics::HookQuerySize,
			.flags        = 0,
			.rva          = site.rva,
			.expected     = other,
			.expectedSize = sizeof(other),
			.reserved     = 0,
		};
		D2RL::Diagnostics::HookStatus status {};
		status.structSize = D2RL::Diagnostics::HookStatusSize;
		if (g_diag != nullptr && g_diag->queryHookStatus(g_ctx, &query, &status) == D2RL::Diagnostics::Result::Success) {
			status.ownerPluginId[sizeof(status.ownerPluginId) - 1] = '\0';
			site.state  = static_cast<int>(status.state);
			site.kind   = static_cast<int>(status.kind);
			site.owners = status.ownerCount;
			site.owner  = status.ownerPluginId;
		}
	}
	if (g_hookNext >= g_hookSites.size()) {
		g_hookStage.store(2);
	}
	LeaveCriticalSection(&g_lock);
}

// Follows a jump through relay code to where it ends up.
uint64_t FollowJump(uint64_t address) {
	for (int hop = 0; hop < 5; ++hop) {
		uint8_t code[16] = {};
		if (!SafeReadBytes(address, code, sizeof(code))) {
			break;
		}
		uint64_t next = 0;
		if (code[0] == 0xE9) {
			int32_t rel = 0;
			memcpy(&rel, code + 1, 4);
			next = address + 5 + static_cast<int64_t>(rel);
		} else if (code[0] == 0xFF && code[1] == 0x25) {
			int32_t rel = 0;
			memcpy(&rel, code + 2, 4);
			if (!SafeReadBytes(address + 6 + static_cast<int64_t>(rel), &next, 8)) {
				break;
			}
		} else if (code[0] == 0x48 && code[1] == 0xB8 && code[10] == 0xFF && code[11] == 0xE0) {
			memcpy(&next, code + 2, 8); // mov rax, target; jmp rax
		} else if (code[0] == 0x49 && code[1] == 0xBB && code[10] == 0x41 && code[11] == 0xFF && code[12] == 0xE3) {
			memcpy(&next, code + 2, 8); // mov r11, target; jmp r11
		} else {
			break;
		}
		if (next < 0x10000) {
			break;
		}
		address = next;
	}
	return address;
}

void ScanHooks() {
	lag::Module* game = g_modules.Find(g_exeBase);
	if (game == nullptr || !game->readable) {
		return;
	}
	const uint64_t base = game->base, size = game->size;
	const uint8_t* mem  = game->mem;

	// executable memory outside the game image, within reach of a 32-bit jump
	std::vector<std::pair<uint64_t, uint64_t>> outside;
	{
		uint64_t       at  = base > 0x80000000ULL ? base - 0x80000000ULL : 0x10000;
		const uint64_t end = base + size + 0x80000000ULL;
		while (at < end) {
			MEMORY_BASIC_INFORMATION info {};
			if (VirtualQuery(reinterpret_cast<LPCVOID>(at), &info, sizeof(info)) == 0) {
				break;
			}
			const uint64_t from = reinterpret_cast<uint64_t>(info.BaseAddress), to = from + info.RegionSize;
			if (info.State == MEM_COMMIT && (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0
			    && (to <= base || from >= base + size)) {
				outside.push_back({ from, to });
			}
			if (to <= at) {
				break;
			}
			at = to;
		}
	}
	const auto isOutsideCode = [&](uint64_t address) {
		const auto next = std::upper_bound(outside.begin(), outside.end(), std::make_pair(address, ~0ULL));
		return next != outside.begin() && address < (next - 1)->second;
	};

	std::map<uint32_t, uint64_t> found; // rva -> first jump target
	uint32_t header = 0;
	uint16_t sections = 0, optionalSize = 0;
	memcpy(&header, mem + 0x3c, 4);
	memcpy(&sections, mem + header + 6, 2);
	memcpy(&optionalSize, mem + header + 20, 2);
	for (uint32_t s = 0; s < sections; ++s) {
		const uint8_t* section = mem + header + 24 + optionalSize + s * 40;
		uint32_t       virtualSize = 0, address = 0, flags = 0;
		memcpy(&virtualSize, section + 8, 4);
		memcpy(&address, section + 12, 4);
		memcpy(&flags, section + 36, 4);
		if ((flags & 0x20000000) == 0 || memcmp(section, ".text", 5) != 0 || uint64_t(address) + virtualSize > size || virtualSize < 16) {
			continue; // only the game's own code section
		}
		const uint8_t* from = mem + address;
		const uint8_t* end  = from + virtualSize - 8;
		for (const uint8_t* p = from; p < end; ++p) {
			p = static_cast<const uint8_t*>(memchr(p, 0xE9, static_cast<size_t>(end - p)));
			if (p == nullptr) {
				break;
			}
			int32_t rel = 0;
			memcpy(&rel, p + 1, 4);
			const uint64_t target = reinterpret_cast<uint64_t>(p) + 5 + static_cast<int64_t>(rel);
			if (target - base >= size && isOutsideCode(target)) {
				found[static_cast<uint32_t>(p - mem)] = target;
			}
		}
	}
	// functions that begin with an indirect jump out of the image (the loader's replacements)
	for (uint32_t i = 0; i < game->funcCount; ++i) {
		const uint32_t rva = game->funcs[i].begin;
		if (uint64_t(rva) + 16 > size) {
			continue;
		}
		const uint8_t* p = mem + rva;
		if ((p[0] == 0xFF && p[1] == 0x25) || (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0)) {
			const uint64_t target = FollowJump(base + rva);
			if (target - base >= size) {
				found[rva] = target;
			}
		}
	}

	std::vector<HookSite> sites;
	for (const auto& [rva, first] : found) {
		HookSite site;
		site.rva = rva;
		memcpy(site.live, mem + rva, sizeof(site.live));
		const uint32_t start = lag::FunctionStart(*game, rva);
		char           text[160];
		if (start == rva) {
			snprintf(text, sizeof(text), "D2R+0x%x (start of a function)", rva);
		} else if (start != 0xFFFFFFFFU) {
			snprintf(text, sizeof(text), "D2R+0x%x (inside the function at D2R+0x%x)", rva, start);
		} else {
			snprintf(text, sizeof(text), "D2R+0x%x", rva);
		}
		site.from          = text;
		const uint64_t end = FollowJump(first);
		site.to            = lag::Describe(g_modules, end, false);
		if (sites.size() < 4000) {
			sites.push_back(site);
		}
	}
	{
		const Locked lock;
		g_hookSites.swap(sites);
		g_hookNext = 0;
	}
	g_hookStage.store(g_diag != nullptr && g_frameStamp.load() != 0 ? 1 : 2);
}

void WriteHooks() {
	std::string text;
	const Locked lock;
	Add(text, "Lag Finder %s - places where the game's code jumps out of the game (hooks), %s\n", kVersion, Stamp(Now(), true).c_str());
	text += "Found by reading the game's code section for jumps that leave it, and the starts of functions for\n";
	text += "indirect jumps. \"owner\" is what D2RLoader answered when asked about that spot.\n";
	text += "A hook written into the middle of a function with an indirect jump is not found this way.\n\n";
	std::map<std::string, int> perTarget;
	for (const HookSite& site : g_hookSites) {
		std::string owner;
		if (site.state == 1) {
			owner = site.owners > 1 ? "several plugins" : site.owner.empty() ? "a plugin (no name given)" : "plugin " + site.owner;
		} else if (site.state == 2) {
			owner = "not a plugin hook known to D2RLoader (the loader's own, or made another way)";
		} else {
			owner = "not asked";
		}
		Add(text, "%-58s -> %-44s owner: %s\n", site.from.c_str(), site.to.c_str(), owner.c_str());
		++perTarget[site.to.substr(0, site.to.find_first_of("+!"))];
	}
	text += "\nby module the jumps go to:\n";
	for (const auto& [module, count] : perTarget) {
		Add(text, "   %5d  %s\n", count, module.c_str());
	}
	SaveText(g_outDir + L"\\hooks.txt", text, false);
	LogF("hook map: %u places written to lag-finder\\hooks.txt", static_cast<unsigned>(g_hookSites.size()));
	g_hookStage.store(3);
}

// ---- the watcher ---------------------------------------------------------------------------

void EverySecond(int64_t now, int seconds) {
	if (g_recentCount > 0) {
		double       sorted[512];
		const size_t count = std::min<size_t>(g_recentCount, 512);
		memcpy(sorted, g_recent, count * sizeof(double));
		std::nth_element(sorted, sorted + count / 2, sorted + count);
		g_typicalMs = sorted[count / 2];
	}
	g_frameTrigger = Ticks(std::min(g_cfg.spikeMs / 2.0, std::max(g_typicalMs * 3, 10.0)));
	if (g_inGame.load()) {
		g_totals.inGameSeconds += 1;
	}
	for (int i = 3; i > 0; --i) {
		g_deathMarks[i] = g_deathMarks[i - 1];
	}
	const uint32_t deaths = g_deaths.load();
	if (g_cfg.timeline && g_second.frames > 0) {
		Add(g_timelineBuffer, "%s,%d,%.2f,%.1f,%d,%.0f,%d,%u\n", Stamp(now, false).c_str(), g_second.frames, g_second.sum / g_second.frames, g_second.worst, g_second.slow,
		    g_second.tickWorst, g_inGame.load() ? g_level.load() : -1, deaths - g_deathMarks[1].deaths);
	}
	g_deathMarks[0] = { now, deaths };
	g_second        = Second {};
	if (seconds % 5 == 0 && !g_timelineBuffer.empty()) {
		SaveText(g_outDir + L"\\timeline.csv", g_timelineBuffer, true);
		g_timelineBuffer.clear();
	}
	if (seconds == 5 || seconds == 20 || seconds == 60 || seconds % 120 == 0) {
		const int64_t before = Now();
		RebuildModules();
		if (seconds == 20) {
			const double  modulesMs = Ms(Now() - before);
			const int64_t middle    = Now();
			RefreshThreads();
			int plugins = 0;
			for (const lag::Module& module : g_modules.list) {
				plugins += module.kind == lag::Kind::Plugin ? 1 : 0;
			}
			LogF("watching: frame thread %s; %u libraries (%d of them plugins) listed in %.1f ms, %u threads in %.1f ms; typical frame %.1f ms. Game updates are timed "
			     "once a game is joined.",
			     ThreadLabel(g_frameTid.load()).c_str(), static_cast<unsigned>(g_modules.list.size()), plugins, modulesMs, static_cast<unsigned>(g_threadIds.size()),
			     Ms(Now() - middle), g_typicalMs);
		}
	}
	if (seconds % 30 == 0) {
		RefreshThreads();
	}
	if (seconds == 5 && g_cfg.unitCounts && !g_unitsLooked) {
		FindUnitTable();
	}
	// The file is written the second after a stall and every 30 s: the game may be closed
	// without the plugin being told.
	PublishSummary(now, g_summaryDirty || seconds % 30 == 0);
	static bool announced = false;
	if (!announced && g_tickTid.load() != 0) {
		announced = true;
		LogF("game updates are being timed: thread %s%s", ThreadLabel(g_tickTid.load()).c_str(),
		     g_tickTid.load() == g_frameTid.load() ? " - the same thread as the frames, so a late update shows as a frame stall" : "");
	}
}

DWORD WINAPI WatcherMain(void*) {
	g_watcherTid = GetCurrentThreadId();
	RebuildModules();
	RefreshThreads();
	g_totals.startedAt = Now();
	g_frameTrigger     = Ticks(g_cfg.spikeMs / 2.0);
	int64_t nextSecond = Now() + Ticks(1000);
	int     seconds    = 0;
	int64_t firstFrame = 0;
	bool    scanned    = false;
	while (!g_stop.load()) {
		Sleep(g_frame.active || g_tick.active || g_profile.active ? 1 : 2);
		const int64_t now = Now();
		DrainBeats();
		Detect(now);
		SampleIfDue(now);
		RollStep(now);
		ProfileStep(now);
		if (g_markRequest.exchange(false)) {
			std::string mark;
			{
				const Locked lock;
				mark.swap(g_markText);
			}
			bool loading = false;
			AppendSpike("[" + Stamp(now, true) + "] MARK " + mark + "\n  where: " + WhereLine(now, &loading) + "\n\n");
		}
		if (firstFrame == 0 && g_frameStamp.load() != 0) {
			firstFrame = now;
		}
		if (g_cfg.hookMap && ((!scanned && firstFrame != 0 && Ms(now - firstFrame) > 25000) || g_hookRequest.exchange(false))) {
			scanned = true;
			RebuildModules();
			ScanHooks();
		}
		if (g_hookStage.load() == 2) {
			WriteHooks();
		}
		if (now >= nextSecond) {
			EverySecond(now, ++seconds);
			nextSecond += Ticks(1000);
			if (nextSecond < now) {
				nextSecond = now + Ticks(1000);
			}
		}
	}
	if (!g_timelineBuffer.empty()) {
		SaveText(g_outDir + L"\\timeline.csv", g_timelineBuffer, true);
	}
	PublishSummary(Now(), true);
	return 0;
}

// ---- what the loader tells us ---------------------------------------------------------------

void __cdecl OnGameplayEvent(const D2RL::PluginContext*, const D2RL::Lifecycle::GameplayEvent* event, void*) noexcept {
	if (!D2RL::Lifecycle::HasGameplayEventField(event, D2RL::Lifecycle::GameplayEventRequiredSize)) {
		return;
	}
	const int64_t now = Now();
	switch (event->kind) {
	case D2RL::Lifecycle::GameplayEventKind::GameJoined:
		g_joinedAt.store(now);
		g_levelAt.store(0);
		g_actAt.store(0);
		g_inGame.store(true);
		break;
	case D2RL::Lifecycle::GameplayEventKind::GameLeft:
		g_inGame.store(false);
		g_tickQueued.store(0);
		g_level.store(-1);
		break;
	case D2RL::Lifecycle::GameplayEventKind::ActChanged:
		g_act.store(event->currentValue);
		if (event->previousValue >= 0) {
			g_actAt.store(now);
		}
		break;
	case D2RL::Lifecycle::GameplayEventKind::LevelChanged:
		g_level.store(event->currentValue);
		g_levelAt.store(now);
		if (!g_inGame.load()) { // joined before this plugin heard of it
			g_joinedAt.store(now);
			g_inGame.store(true);
		}
		break;
	default:
		break;
	}
}

void __cdecl OnMonsterDeath(const D2RL::PluginContext*, const D2RL::Lifecycle::MonsterDeathEvent*, void*) noexcept {
	g_deaths.fetch_add(1, std::memory_order_relaxed);
}

#include "repair_check.h"

D2RL::ConsoleCommandResult __cdecl OnConsole(D2R::Game::Client*, const D2RL::ConsoleCommandContext* command, void*) noexcept {
	std::string args = command != nullptr && command->args != nullptr ? std::string(command->args, command->argsLength) : "";
	while (!args.empty() && (args.back() == ' ' || args.back() == '\r' || args.back() == '\n')) {
		args.pop_back();
	}
	while (!args.empty() && args.front() == ' ') {
		args.erase(args.begin());
	}
	const std::string lower = Lower(args);
	const auto        say   = [](const std::string& text) {
        size_t from = 0;
        while (from < text.size()) {
            const size_t end = text.find('\n', from);
            g_ctx->WriteConsoleMessage(text.substr(from, end == std::string::npos ? std::string::npos : end - from).c_str());
            if (end == std::string::npos) {
                break;
            }
            from = end + 1;
        }
	};
	if (!g_cfg.enabled) {
		say("Lag Finder is turned off in lag-finder.toml");
	} else if (lower.empty() || lower == "status") {
		std::string text;
		{
			const Locked lock;
			text = g_summaryText;
		}
		say(text.empty() ? "Lag Finder: nothing measured yet" : text);
	} else if (lower.rfind("profile", 0) == 0) {
		int seconds = atoi(lower.c_str() + 7);
		seconds     = seconds <= 0 ? 30 : std::clamp(seconds, 5, 300);
		g_profileRequest.store(seconds);
		char text[160];
		snprintf(text, sizeof(text), "Lag Finder: sampling for %d s. Keep playing; the result goes to the lag-finder folder.", seconds);
		say(text);
	} else if (lower.rfind("mark", 0) == 0) {
		{
			const Locked lock;
			g_markText = args.size() > 4 ? args.substr(args.find_first_not_of(' ', 4) != std::string::npos ? args.find_first_not_of(' ', 4) : args.size()) : "";
		}
		g_markRequest.store(true);
		say("Lag Finder: marked this moment in spikes.log");
	} else if (lower == "repair") {
		say(repair::Start());
	} else if (lower == "hooks") {
		g_hookRequest.store(true);
		say("Lag Finder: reading the game's code for hooks; the list goes to lag-finder\\hooks.txt");
	} else {
		say("lag            what was measured so far\nlag profile 30 sample for 30 s and write where the time goes\nlag mark text  note this moment in spikes.log\nlag hooks      "
		    "list again where plugins hook the game\nlag repair     Repair All does nothing? compare both copies of your equipped items");
		return D2RL::ConsoleCommandResult::InvalidArguments;
	}
	return D2RL::ConsoleCommandResult::Handled;
}

// ---- settings ------------------------------------------------------------------------------

Config LoadConfig() {
	Config      config;
	static char text[16384];
	memset(text, 0, sizeof(text));
	if (!g_ctx->ReadConfig(text, sizeof(text) - 1)) {
		LogF("could not read lag-finder.toml; using the built-in settings");
		return config;
	}
	const char* cursor = text;
	while (*cursor != '\0') {
		const char* end = strchr(cursor, '\n');
		std::string line(cursor, end != nullptr ? static_cast<size_t>(end - cursor) : strlen(cursor));
		cursor = end != nullptr ? end + 1 : cursor + line.size();
		size_t start = 0;
		while (start < line.size() && (line[start] == ' ' || line[start] == '\t' || static_cast<unsigned char>(line[start]) >= 0x80)) {
			++start; // also skips a byte-order mark
		}
		line = line.substr(start);
		const size_t equals = line.find('=');
		if (line.empty() || line[0] == '#' || line[0] == '[' || equals == std::string::npos) {
			continue;
		}
		std::string key = line.substr(0, equals), value = line.substr(equals + 1);
		value = value.substr(0, value.find('#'));
		const auto trim = [](std::string& s) {
			while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
				s.pop_back();
			}
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
				s.erase(s.begin());
			}
		};
		trim(key);
		trim(value);
		const bool on     = Lower(value) == "true";
		const int  number = atoi(value.c_str());
		if (key == "enabled") {
			config.enabled = on;
		} else if (key == "spike_ms") {
			config.spikeMs = std::clamp(number, 10, 5000);
		} else if (key == "tick_spike_ms") {
			config.tickSpikeMs = std::clamp(number, 60, 5000);
		} else if (key == "trace_stalls") {
			config.traceStalls = on;
		} else if (key == "sample_ms") {
			config.sampleMs = std::clamp(number, 1, 50);
		} else if (key == "timeline") {
			config.timeline = on;
		} else if (key == "hook_map") {
			config.hookMap = on;
		} else if (key == "ignore_background") {
			config.ignoreBackground = on;
		} else if (key == "unit_counts") {
			config.unitCounts = on;
		} else if (key == "repair_layer_fix") {
			config.repairLayerFix = on;
		}
	}
	return config;
}

std::wstring OutputFolder(const D2RL::PluginContext* context) {
	// ...\d2rloader\logs\lag-finder.log  ->  ...\d2rloader\lag-finder
	std::wstring root;
	if (context->pluginLogPath != nullptr) {
		root               = context->pluginLogPath;
		const size_t slash = root.find_last_of(L"\\/");
		root               = slash != std::wstring::npos ? root.substr(0, slash) : L"";
		const size_t above = root.find_last_of(L"\\/");
		root               = above != std::wstring::npos ? root.substr(0, above) : L"";
	}
	if (root.empty() && context->modDirectory != nullptr) {
		root = std::wstring(context->modDirectory) + L"\\d2rloader";
	}
	if (root.empty()) {
		wchar_t     path[1024] = {};
		const DWORD length     = GetModuleFileNameW(nullptr, path, 1000);
		root                   = std::wstring(path, length < 1000 ? length : 0);
		const size_t slash     = root.find_last_of(L'\\');
		root                   = slash != std::wstring::npos ? root.substr(0, slash) : L".";
	}
	CreateDirectoryW(root.c_str(), nullptr);
	root += L"\\lag-finder";
	CreateDirectoryW(root.c_str(), nullptr);
	return root;
}

constexpr D2RL::PluginInfo kPluginInfo {
	.infoSize    = D2RL::PluginInfoSize,
	.abiVersion  = D2RL_PLUGIN_ABI_VERSION,
	.id          = "lag-finder",
	.name        = "Lag Finder",
	.version     = kVersion,
	.author      = "Latedozer",
	.description = "Finds what a lag spike was spent on: which plugin, which part of the game, graphics or disk.",
	// NativeHooks only for ItemService::editNativeItem, which "lag repair" uses to READ the
	// server copy of an item.
	.flags       = static_cast<D2RL::PluginFlags>(static_cast<uint32_t>(D2RL::PluginFlags::Shared) | static_cast<uint32_t>(D2RL::PluginFlags::NativeHooks)),
	.reserved    = {},
};

}

D2RL_PLUGIN_EXPORT auto D2RLoaderGetPluginInfo() noexcept -> const D2RL::PluginInfo* {
	return &kPluginInfo;
}

D2RL_PLUGIN_EXPORT auto D2RLoaderLoadPlugin(const D2RL::PluginContext* context) noexcept -> bool {
	if (context == nullptr || context->GetApi() == nullptr) {
		return false;
	}
	g_ctx = context;
	LARGE_INTEGER frequency;
	QueryPerformanceFrequency(&frequency);
	g_ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
	InitializeCriticalSection(&g_lock);
	g_exeBase = context->exeBase != 0 ? context->exeBase : reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&D2RLoaderGetPluginInfo), &g_self);

	LogF("Lag Finder %s loading (D2R %s, SDK %s)", kVersion, context->buildVersion != nullptr ? context->buildVersion : "?", D2RL_SDK_VERSION);
	static_cast<void>(context->RegisterConsoleCommand("lag", OnConsole, "Lag Finder: what was measured; 'lag profile 30', 'lag mark', 'lag hooks', 'lag repair'"));
	g_cfg = LoadConfig();
	if (!g_cfg.enabled) {
		LogF("turned off in lag-finder.toml: nothing is measured");
		return true;
	}

	if (context->QueryService(&g_overlay) != D2RL::ServiceQueryResult::Success
	    || !D2RL::HasOverlayServiceField(g_overlay, offsetof(D2RL::OverlayService, unregisterFrameCallback) + sizeof(void*))) {
		g_overlay = nullptr;
		LogF("this D2RLoader has no per-frame callback (overlay service): frames can not be timed, Lag Finder stays idle");
		return true;
	}
	const D2RL::Overlay::CallbackRegistration registration {
		.structSize = D2RL::Overlay::CallbackRegistrationSize,
		.flags      = 0,
		.phase      = D2RL::Overlay::Phase::AfterGameUi,
		.priority   = 0,
		.callback   = OnFrame,
		.userData   = nullptr,
	};
	D2RL::Overlay::CallbackHandle handle = D2RL::Overlay::InvalidCallbackHandle;
	const auto                    result = g_overlay->registerFrameCallback(context, &registration, &handle);
	if (result != D2RL::Overlay::Result::Success) {
		LogF("the per-frame callback was refused (result %u): Lag Finder stays idle", static_cast<unsigned>(result));
		return true;
	}

	if (context->QueryService(&g_threads) != D2RL::ServiceQueryResult::Success || !D2RL::HasThreadServiceField(g_threads, D2RL::ThreadServiceRequiredSize)) {
		g_threads = nullptr;
		LogF("no thread service: game updates are not timed (frames still are)");
	}
	if (context->QueryService(&g_diag) != D2RL::ServiceQueryResult::Success || !D2RL::HasDiagnosticsServiceField(g_diag, D2RL::DiagnosticsServiceRequiredSize)) {
		g_diag = nullptr;
	}
	const D2RL::LifecycleService* lifecycle = nullptr;
	if (context->QueryService(&lifecycle) == D2RL::ServiceQueryResult::Success
	    && D2RL::HasLifecycleServiceField(lifecycle, offsetof(D2RL::LifecycleService, unregisterGameplayEventListener))) {
		using Kind = D2RL::Lifecycle::GameplayEventKind;
		for (const Kind kind : { Kind::GameJoined, Kind::GameLeft, Kind::ActChanged, Kind::LevelChanged }) {
			D2RL::Lifecycle::GameplayEventListener listener {};
			listener.structSize = D2RL::Lifecycle::GameplayEventListenerSize;
			listener.kind       = kind;
			listener.callback   = OnGameplayEvent;
			D2RL::Lifecycle::ListenerHandle listenerHandle = D2RL::Lifecycle::InvalidHandle;
			static_cast<void>(lifecycle->registerGameplayEventListener(context, &listener, &listenerHandle));
		}
		if (D2RL::HasLifecycleServiceField(lifecycle, D2RL::LifecycleServiceRequiredSize) && lifecycle->registerMonsterDeathListener != nullptr) {
			D2RL::Lifecycle::MonsterDeathListener deaths {};
			deaths.structSize = D2RL::Lifecycle::MonsterDeathListenerSize;
			deaths.callback   = OnMonsterDeath;
			D2RL::Lifecycle::ListenerHandle deathHandle = D2RL::Lifecycle::InvalidHandle;
			static_cast<void>(lifecycle->registerMonsterDeathListener(context, &deaths, &deathHandle));
		}
	} else {
		LogF("no lifecycle service: stalls are reported without the level they happened in");
	}

	g_outDir = OutputFolder(context);
	{
		// keep the previous session's files beside the new ones
		const std::wstring spikes = g_outDir + L"\\spikes.log", timeline = g_outDir + L"\\timeline.csv";
		WIN32_FILE_ATTRIBUTE_DATA data {};
		if (GetFileAttributesExW(spikes.c_str(), GetFileExInfoStandard, &data) != 0 && data.nFileSizeLow > 4 * 1024 * 1024) {
			MoveFileExW(spikes.c_str(), (g_outDir + L"\\spikes.old.log").c_str(), MOVEFILE_REPLACE_EXISTING);
		}
		MoveFileExW(timeline.c_str(), (g_outDir + L"\\timeline.previous.csv").c_str(), MOVEFILE_REPLACE_EXISTING);
		if (g_cfg.timeline) {
			WriteFileText(timeline, "time,frames,average_ms,worst_ms,frames_over_spike_ms,worst_update_wait_ms,level,monster_deaths\n", false);
		}
		std::string opening;
		Add(opening, "======== Lag Finder %s, session started %s; a stall = a frame of %d ms or more ========\n\n", kVersion, Stamp(Now(), true).c_str(), g_cfg.spikeMs);
		WriteFileText(spikes, opening, true);
	}

	// The writer first: from here on every log line and file goes through it.
	InitializeCriticalSection(&g_writeLock);
	g_writeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	g_writerStop.store(false);
	if (g_writeEvent != nullptr) {
		g_writer = CreateThread(nullptr, 0, WriterMain, nullptr, 0, nullptr);
	}
	if (g_writer == nullptr) {
		LogF("could not start the writer thread: files and log lines are written by the watcher itself");
	}

	g_stop.store(false);
	g_watcher = CreateThread(nullptr, 0, WatcherMain, nullptr, 0, nullptr);
	if (g_watcher == nullptr) {
		LogF("could not start the watcher thread (error %lu): Lag Finder stays idle", GetLastError());
		return true;
	}
	if (g_cfg.repairLayerFix) {
		repair::ApplyLayerFix();
	}
	LogF("active: stall = frame of %d ms or more; game update %d ms or more late; tracing %s; files in %s", g_cfg.spikeMs, g_cfg.tickSpikeMs,
	     g_cfg.traceStalls ? "on" : "off (timing only)", Narrow(g_outDir.c_str()).c_str());
	return true;
}

D2RL_PLUGIN_EXPORT void D2RLoaderUnloadPlugin() noexcept {
	if (g_watcher != nullptr) {
		g_stop.store(true);
		WaitForSingleObject(g_watcher, 3000);
		CloseHandle(g_watcher);
		g_watcher = nullptr;
	}
	// Then the writer, once it has written what the watcher handed it last.
	if (g_writer != nullptr) {
		g_writerStop.store(true);
		SetEvent(g_writeEvent);
		const bool finished = WaitForSingleObject(g_writer, 4000) == WAIT_OBJECT_0;
		if (finished) {
			CloseHandle(g_writer);
			g_writer = nullptr; // LogF writes directly again
			CloseHandle(g_writeEvent);
			g_writeEvent = nullptr;
			if (g_writeDropped.load() > 0) {
				LogF("%u writes were dropped because the disk could not keep up", g_writeDropped.load());
			}
		}
	}
	g_ctx = nullptr;
}
