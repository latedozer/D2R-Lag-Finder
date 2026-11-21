// Stand-in loader: loads the Lag Finder DLL the way D2RLoader does, without the game, and
// makes stalls whose cause is known, to check the report blames the right thing (run under Wine):
//
//   fake_host.exe <lag finder dll> <slow plugin dll> <work dir> <config toml> <full | timing>
//
// What it stands in for:
//  * the loader's plugin API and its Overlay, Thread, Lifecycle and Diagnostics services;
//  * the game: this program's main thread "draws frames" (calls the per-frame callbacks about
//    125 times a second) and a second thread "runs game updates" (25 a second);
//  * another plugin: slow_plugin.dll, loaded from a folder named plugins, with one of this
//    program's functions hooked to jump into it.
// Then it reads back what the plugin wrote.
#include <D2RLPlugin/api.h>

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int         g_failures = 0;
std::string g_config;

void Fail(const std::string& what) {
	printf("FAIL: %s\n", what.c_str());
	++g_failures;
}
void Check(bool ok, const std::string& what) {
	printf("  %s: %s\n", ok ? "ok  " : "FAIL", what.c_str());
	if (!ok) ++g_failures;
}

std::wstring Wide(const std::string& s) {
	return std::wstring(s.begin(), s.end());
}

bool ReadAll(const std::wstring& path, std::string& out) {
	const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
	if (file == INVALID_HANDLE_VALUE) return false;
	LARGE_INTEGER size {};
	GetFileSizeEx(file, &size);
	out.resize(static_cast<size_t>(size.QuadPart));
	DWORD      read = 0;
	const bool ok   = out.empty() || (ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &read, nullptr) != 0 && read == out.size());
	CloseHandle(file);
	return ok;
}

int64_t Now() {
	LARGE_INTEGER value;
	QueryPerformanceCounter(&value);
	return value.QuadPart;
}
int64_t g_perMs = 1;

// --- the loader's API ----------------------------------------------------------------------

CRITICAL_SECTION g_hostLock;

volatile int g_slowLogMs = 0; // while set, every log line takes this long (a slow disk)

void __cdecl Log(const D2RL::PluginContext*, const char* message) noexcept {
	printf("  [plugin] %s\n", message);
	fflush(stdout);
	if (g_slowLogMs > 0) Sleep(static_cast<DWORD>(g_slowLogMs));
}

// The loader's logWarn: stores the line on the disk before it returns, the way D2RLoader's
// logger does. For g_flushMs it keeps writing and flushing, so the disk wait is long enough
// to be seen.
std::wstring g_flushPath;
volatile int g_flushMs = 0;
__attribute__((noinline)) void __cdecl HostLogWarn(const D2RL::PluginContext*, const char* message) noexcept {
	printf("  [plugin, to disk] %s\n", message);
	const HANDLE file = CreateFileW(g_flushPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE) return;
	static char line[4096];
	memset(line, 'x', sizeof(line));
	LARGE_INTEGER frequency, start, now;
	QueryPerformanceFrequency(&frequency);
	QueryPerformanceCounter(&start);
	do {
		DWORD written = 0;
		WriteFile(file, line, sizeof(line), &written, nullptr);
		FlushFileBuffers(file);
		QueryPerformanceCounter(&now);
	} while ((now.QuadPart - start.QuadPart) * 1000 < frequency.QuadPart * g_flushMs);
	CloseHandle(file);
}
bool __cdecl EnsureConfig(const D2RL::PluginContext*, const char*) noexcept {
	return true;
}
bool __cdecl ReadConfig(const D2RL::PluginContext*, char* output, uint32_t outputSize, uint32_t* requiredSize) noexcept {
	if (requiredSize != nullptr) *requiredSize = static_cast<uint32_t>(g_config.size() + 1);
	if (output == nullptr || outputSize <= g_config.size()) return false;
	memcpy(output, g_config.c_str(), g_config.size() + 1);
	return true;
}
bool __cdecl WriteConfig(const D2RL::PluginContext*, const char*) noexcept {
	return true;
}
bool __cdecl NoPatchBytes(const D2RL::PluginContext*, uint64_t, const void*, uint32_t, const void*, uint32_t) noexcept {
	Fail("the plugin tried to patch the game");
	return false;
}
bool __cdecl NoPatchFill(const D2RL::PluginContext*, uint64_t, const void*, uint32_t, uint8_t, uint32_t) noexcept {
	Fail("the plugin tried to patch the game");
	return false;
}
bool __cdecl NoPatchWrite(const D2RL::PluginContext*, uint64_t, const void*, uint32_t, uint64_t, uint32_t) noexcept {
	Fail("the plugin tried to patch the game");
	return false;
}
bool __cdecl NoPatchRel32(const D2RL::PluginContext*, uint64_t, const void*, uint32_t, uint64_t, uint32_t, D2RL::Rel32PatchKind) noexcept {
	Fail("the plugin tried to patch the game");
	return false;
}
bool __cdecl CheckExpectedBytes(const D2RL::PluginContext*, uint64_t, const void*, uint32_t) noexcept {
	return false;
}
bool __cdecl NoInlineHook(const D2RL::PluginContext*, const D2RL::InlineHookRegistration*) noexcept {
	Fail("the plugin tried to hook the game");
	return false;
}

D2RL::ConsoleCommandCallback g_console = nullptr;
bool __cdecl RegisterConsoleCommand(const D2RL::PluginContext*, const D2RL::ConsoleCommandRegistration* command) noexcept {
	g_console = command->callback;
	return true;
}
std::string g_consoleText;
void __cdecl WriteConsoleMessage(const D2RL::PluginContext*, const char* message, D2RL::ConsoleMessageKind) noexcept {
	printf("  [console] %s\n", message);
	g_consoleText += message;
	g_consoleText += "\n";
}

// overlay: per-frame callbacks
std::vector<D2RL::Overlay::CallbackRegistration> g_frameCallbacks;
D2RL::Overlay::Result __cdecl RegisterFrameCallback(const D2RL::PluginContext*, const D2RL::Overlay::CallbackRegistration* registration, D2RL::Overlay::CallbackHandle* handle) noexcept {
	g_frameCallbacks.push_back(*registration);
	*handle = g_frameCallbacks.size();
	return D2RL::Overlay::Result::Success;
}
D2RL::Overlay::Result __cdecl UnregisterFrameCallback(const D2RL::PluginContext*, D2RL::Overlay::CallbackHandle) noexcept {
	return D2RL::Overlay::Result::Success;
}
D2RL::OverlayService g_overlayService {};

// threads: jobs for the game-update thread
struct Job {
	D2RL::Threads::Callback callback;
	void*                   userData;
};
std::vector<Job> g_jobs;
bool             g_gameRunning = false;
D2RL::Threads::Result __cdecl RunOnGameThread(const D2RL::PluginContext*, D2RL::Threads::Callback callback, void* userData) noexcept {
	if (!g_gameRunning) return D2RL::Threads::Result::Unavailable;
	EnterCriticalSection(&g_hostLock);
	g_jobs.push_back({ callback, userData });
	LeaveCriticalSection(&g_hostLock);
	return D2RL::Threads::Result::Success;
}
D2RL::Threads::Result __cdecl RunOnUiThread(const D2RL::PluginContext*, D2RL::Threads::Callback, void*) noexcept {
	return D2RL::Threads::Result::Unavailable;
}
D2RL::ThreadService g_threadService {};

// lifecycle: listeners
std::vector<D2RL::Lifecycle::GameplayEventListener> g_listeners;
D2RL::Lifecycle::MonsterDeathCallback               g_deathCallback = nullptr;
D2RL::Lifecycle::Result __cdecl RegisterGameplay(const D2RL::PluginContext*, const D2RL::Lifecycle::GameplayEventListener* listener, D2RL::Lifecycle::ListenerHandle* handle) noexcept {
	g_listeners.push_back(*listener);
	*handle = g_listeners.size();
	return D2RL::Lifecycle::Result::Success;
}
D2RL::Lifecycle::Result __cdecl RegisterDeath(const D2RL::PluginContext*, const D2RL::Lifecycle::MonsterDeathListener* listener, D2RL::Lifecycle::ListenerHandle* handle) noexcept {
	g_deathCallback = listener->callback;
	*handle         = 1;
	return D2RL::Lifecycle::Result::Success;
}
D2RL::Lifecycle::Result __cdecl RegisterTables(const D2RL::PluginContext*, const D2RL::Lifecycle::DataTablesLoadedListener*, D2RL::Lifecycle::ListenerHandle* handle) noexcept {
	*handle = 1;
	return D2RL::Lifecycle::Result::Success;
}
D2RL::Lifecycle::Result __cdecl Unregister(const D2RL::PluginContext*, D2RL::Lifecycle::ListenerHandle) noexcept {
	return D2RL::Lifecycle::Result::Success;
}
D2RL::LifecycleService g_lifecycleService {};

// diagnostics: knows about one hook
uint64_t g_hookRva   = 0;
int      g_hookAsked = 0;
D2RL::Diagnostics::Result __cdecl QueryHookStatus(const D2RL::PluginContext*, const D2RL::Diagnostics::HookQuery* query, D2RL::Diagnostics::HookStatus* status) noexcept {
	status->state      = D2RL::Diagnostics::ModificationState::Untracked;
	status->ownerCount = 0;
	if (query->rva <= g_hookRva && g_hookRva < query->rva + query->expectedSize) {
		++g_hookAsked;
		status->state      = D2RL::Diagnostics::ModificationState::Tracked;
		status->kind       = D2RL::Diagnostics::ModificationKind::InlineHook;
		status->ownerCount = 1;
		strcpy(status->ownerPluginId, "slow-plugin");
	}
	return D2RL::Diagnostics::Result::Success;
}
D2RL::Diagnostics::Result __cdecl EnumerateRanges(const D2RL::PluginContext*, const D2RL::Diagnostics::HookQuery*, D2RL::Diagnostics::ModificationRange*, uint32_t, uint32_t* count) noexcept {
	*count = 0;
	return D2RL::Diagnostics::Result::Success;
}
D2RL::DiagnosticsService g_diagnosticsService {};

D2RL::ServiceQueryResult __cdecl QueryService(const D2RL::PluginContext*, D2RL::ServiceId id, uint32_t, const void** service) noexcept {
	*service = nullptr;
	switch (id) {
	case D2RL::ServiceId::Overlay: *service = &g_overlayService; break;
	case D2RL::ServiceId::Thread: *service = &g_threadService; break;
	case D2RL::ServiceId::Lifecycle: *service = &g_lifecycleService; break;
	case D2RL::ServiceId::Diagnostics: *service = &g_diagnosticsService; break;
	default: return D2RL::ServiceQueryResult::UnknownService;
	}
	return D2RL::ServiceQueryResult::Success;
}

// --- the "game" ------------------------------------------------------------------------------

using SlowFn = uint64_t (*)(int);
SlowFn g_slowBurn = nullptr, g_slowWait = nullptr, g_slowLog = nullptr;
D2RL::PluginContext g_context {};
uint64_t            g_frameNumber = 0;
bool                g_deliverFrames = true;
volatile int        g_gameStallMs = 0;  // the game-update thread burns this long, once
volatile bool       g_stopGame    = false;
std::wstring        g_readPath;

__attribute__((noinline)) uint64_t GameBurn(int ms) {
	const int64_t     until = Now() + g_perMs * ms;
	volatile uint64_t value = 3;
	while (Now() < until) {
		for (int i = 0; i < 2000; ++i) value = value * 2862933555777941757ULL + 3037000493ULL;
	}
	return value;
}

__attribute__((noinline)) uint64_t GameWait(int ms) {
	Sleep(static_cast<DWORD>(ms));
	volatile uint64_t done = 1;
	return done;
}

__attribute__((noinline)) uint64_t GameFiles(int ms) {
	const int64_t     until = Now() + g_perMs * ms;
	static char       buffer[1 << 16];
	volatile uint64_t total = 0;
	while (Now() < until) {
		const HANDLE file = CreateFileW(g_readPath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (file == INVALID_HANDLE_VALUE) break;
		DWORD read = 0;
		while (ReadFile(file, buffer, sizeof(buffer), &read, nullptr) != 0 && read != 0) total = total + read;
		CloseHandle(file);
	}
	return total;
}

__attribute__((noinline)) uint64_t CallPlugin(SlowFn function, int ms) {
	volatile uint64_t result = function(ms);
	return result + 1;
}

// A function of the "game" that gets hooked: its first bytes are replaced by a jump.
__attribute__((noinline)) uint64_t HookedGameFunction(int value) {
	volatile uint64_t result = static_cast<uint64_t>(value) * 3;
	for (int i = 0; i < 4; ++i) result = result + i;
	return result;
}

DWORD WINAPI SpinThread(void* ms) {
	CallPlugin(g_slowBurn, static_cast<int>(reinterpret_cast<intptr_t>(ms)));
	return 0;
}

DWORD WINAPI GameThread(void*) {
	while (!g_stopGame) {
		if (g_gameStallMs > 0) {
			const int ms  = g_gameStallMs;
			g_gameStallMs = 0;
			CallPlugin(g_slowBurn, ms);
		}
		EnterCriticalSection(&g_hostLock);
		std::vector<Job> jobs;
		jobs.swap(g_jobs);
		LeaveCriticalSection(&g_hostLock);
		for (const Job& job : jobs) job.callback(&g_context, job.userData);
		Sleep(40);
	}
	return 0;
}

__attribute__((noinline)) void DrawFrame() {
	if (!g_deliverFrames) return;
	D2RL::Overlay::Frame frame {};
	frame.structSize       = D2RL::Overlay::FrameSize;
	frame.frameNumber      = ++g_frameNumber;
	frame.screenWidth      = 1920;
	frame.screenHeight     = 1080;
	frame.deltaTimeSeconds = 0.008f;
	for (const auto& callback : g_frameCallbacks) callback.callback(&g_context, &frame, callback.userData);
}

// Ordinary frames for the given time; workMs of each frame is spent in the other plugin.
void RunFrames(int ms, int workMs = 0) {
	const int64_t until = Now() + g_perMs * ms;
	while (Now() < until) {
		if (workMs > 0) CallPlugin(g_slowBurn, workMs);
		Sleep(static_cast<DWORD>(8 - (workMs > 0 ? std::min(workMs, 6) : 0)));
		DrawFrame();
	}
}

void Fire(D2RL::Lifecycle::GameplayEventKind kind, int previous, int current) {
	D2RL::Lifecycle::GameplayEvent event {};
	event.structSize    = D2RL::Lifecycle::GameplayEventSize;
	event.kind          = kind;
	event.previousValue = previous;
	event.currentValue  = current;
	for (const auto& listener : g_listeners) {
		if (listener.kind == kind) listener.callback(&g_context, &event, listener.userData);
	}
}

void Console(const char* args) {
	if (g_console == nullptr) {
		Fail("no console command was registered");
		return;
	}
	D2RL::ConsoleCommandContext command {};
	command.contextSize = D2RL::ConsoleCommandContextSize;
	command.name        = "lag";
	command.nameLength  = 3;
	command.args        = args;
	command.argsLength  = static_cast<uint32_t>(strlen(args));
	command.plugin      = &g_context;
	g_console(nullptr, &command, nullptr);
}

void Mark(const char* name) {
	Console((std::string("mark ") + name).c_str());
	RunFrames(60);
}

// Writes a jump at the start of HookedGameFunction that leads, through a relay close by, into
// the other plugin: what an inline hook looks like in memory.
bool InstallFakeHook() {
	uint8_t*       function = reinterpret_cast<uint8_t*>(&HookedGameFunction);
	const uint64_t image    = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
	uint8_t*       relay    = nullptr;
	for (uint64_t at = (image & ~0xFFFFULL) - 0x10000; at > image - 0x40000000ULL && relay == nullptr; at -= 0x10000) {
		relay = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(at), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
	}
	if (relay == nullptr) return false;
	const uint8_t jumpAbsolute[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
	const uint64_t target         = reinterpret_cast<uint64_t>(g_slowBurn);
	memcpy(relay, jumpAbsolute, 6);
	memcpy(relay + 6, &target, 8);
	DWORD old = 0;
	if (VirtualProtect(function, 16, PAGE_EXECUTE_READWRITE, &old) == 0) return false;
	const int32_t rel = static_cast<int32_t>(reinterpret_cast<int64_t>(relay) - (reinterpret_cast<int64_t>(function) + 5));
	function[0]       = 0xE9;
	memcpy(function + 1, &rel, 4);
	VirtualProtect(function, 16, old, &old);
	FlushInstructionCache(GetCurrentProcess(), function, 16);
	g_hookRva = reinterpret_cast<uint64_t>(function) - image;
	return true;
}

// The part of the text after "MARK <name>" up to the next MARK.
std::string Section(const std::string& text, const char* name) {
	const size_t at = text.find(std::string("MARK ") + name + "\n");
	if (at == std::string::npos) return "";
	const size_t next = text.find("] MARK ", at + 5);
	return text.substr(at, next == std::string::npos ? std::string::npos : next - at);
}

int Count(const std::string& text, const char* what) {
	int count = 0;
	for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++count;
	return count;
}

// The percentage that follows `before` in the text, or -1.
int PercentAfter(const std::string& text, const std::string& before) {
	const size_t at = text.find(before);
	return at == std::string::npos ? -1 : atoi(text.c_str() + at + before.size());
}

DWORD WINAPI Unloader(void* unload) {
	Sleep(100);
	reinterpret_cast<D2RL::UnloadPluginFn>(unload)();
	return 0;
}

}

// D2RCore's import slot for FlushFileBuffers (as the plugins find it)
void** FindFlushSlot(HMODULE module) {
	const auto base = reinterpret_cast<uintptr_t>(module);
	const auto* nt  = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name != 0; ++d) {
		const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + d->OriginalFirstThunk);
		auto*       slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + d->FirstThunk);
		for (size_t i = 0; d->OriginalFirstThunk != 0 && names[i].u1.AddressOfData != 0; ++i) {
			if (!IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)
				&& strcmp(reinterpret_cast<const char*>(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData)->Name), "FlushFileBuffers") == 0) {
				return reinterpret_cast<void**>(&slots[i].u1.Function);
			}
		}
	}
	return nullptr;
}

int main(int argc, char** argv) {
	setvbuf(stdout, nullptr, _IONBF, 0);
	if (argc < 6) {
		printf("usage: fake_host <lag finder dll> <slow plugin dll> <work dir> <config toml> <full | timing>\n");
		return 2;
	}
	const std::string work = argv[3];
	const bool        full = strcmp(argv[5], "full") == 0;
	LoadLibraryW(L"D2RCore.dll"); // the stand-in next to this program: the summary reads its flush import
	if (!ReadAll(Wide(argv[4]), g_config)) {
		printf("cannot read the config %s\n", argv[4]);
		return 2;
	}
	LARGE_INTEGER frequency;
	QueryPerformanceFrequency(&frequency);
	g_perMs = frequency.QuadPart / 1000;
	InitializeCriticalSection(&g_hostLock);

	const std::wstring loaderDir = Wide(work + "\\d2rloader");
	const std::wstring outDir    = loaderDir + L"\\lag-finder";
	const std::wstring logPath   = loaderDir + L"\\logs\\lag-finder.log";
	const std::wstring modDir    = Wide(work);
	g_readPath                   = Wide(argv[1]); // any file of some size: the plugin DLL itself

	const HMODULE slow = LoadLibraryA(argv[2]);
	if (slow == nullptr) {
		printf("cannot load %s (error %lu)\n", argv[2], GetLastError());
		return 2;
	}
	g_slowBurn = reinterpret_cast<SlowFn>(reinterpret_cast<void*>(GetProcAddress(slow, "SlowBurn")));
	g_slowWait = reinterpret_cast<SlowFn>(reinterpret_cast<void*>(GetProcAddress(slow, "SlowWait")));
	g_slowLog = reinterpret_cast<SlowFn>(reinterpret_cast<void*>(GetProcAddress(slow, "SlowLog")));
	using SetLogFn  = void (*)(void (*)(const void*, const char*));
	const auto setLog = reinterpret_cast<SetLogFn>(reinterpret_cast<void*>(GetProcAddress(slow, "SetLog")));
	if (g_slowBurn == nullptr || g_slowWait == nullptr || g_slowLog == nullptr || setLog == nullptr) return 2;
	setLog(reinterpret_cast<void (*)(const void*, const char*)>(reinterpret_cast<void*>(&HostLogWarn)));
	g_flushPath = Wide(work + "\\flush-test.log");
	if (!InstallFakeHook()) {
		printf("could not set up the stand-in hook\n");
		return 2;
	}

	g_overlayService.serviceSize             = D2RL::OverlayServiceSize;
	g_overlayService.serviceVersion          = D2RL::OverlayService::AbiVersion;
	g_overlayService.registerFrameCallback   = RegisterFrameCallback;
	g_overlayService.unregisterFrameCallback = UnregisterFrameCallback;
	g_threadService.serviceSize              = D2RL::ThreadServiceSize;
	g_threadService.serviceVersion           = D2RL::ThreadService::AbiVersion;
	g_threadService.runOnUiThread            = RunOnUiThread;
	g_threadService.runOnGameThread          = RunOnGameThread;
	g_lifecycleService.serviceSize                        = D2RL::LifecycleServiceSize;
	g_lifecycleService.serviceVersion                     = D2RL::LifecycleService::AbiVersion;
	g_lifecycleService.registerDataTablesLoadedListener   = RegisterTables;
	g_lifecycleService.unregisterDataTablesLoadedListener = Unregister;
	g_lifecycleService.registerGameplayEventListener      = RegisterGameplay;
	g_lifecycleService.unregisterGameplayEventListener    = Unregister;
	g_lifecycleService.registerMonsterDeathListener       = RegisterDeath;
	g_lifecycleService.unregisterMonsterDeathListener     = Unregister;
	g_diagnosticsService.serviceSize                 = D2RL::DiagnosticsServiceSize;
	g_diagnosticsService.serviceVersion              = D2RL::DiagnosticsService::AbiVersion;
	g_diagnosticsService.queryHookStatus             = QueryHookStatus;
	g_diagnosticsService.enumerateModificationRanges = EnumerateRanges;

	static D2RL::PluginApi api {};
	api.apiSize                = D2RL::PluginApiSize;
	api.logInfo = api.logError = Log;
	api.logWarn                = HostLogWarn;
	api.ensureConfig           = EnsureConfig;
	api.readConfig             = ReadConfig;
	api.writeConfig            = WriteConfig;
	api.patchBytes             = NoPatchBytes;
	api.patchFill              = NoPatchFill;
	api.patchWrite             = NoPatchWrite;
	api.patchRel32             = NoPatchRel32;
	api.checkExpectedBytes     = CheckExpectedBytes;
	api.registerConsoleCommand = RegisterConsoleCommand;
	api.writeConsoleMessage    = WriteConsoleMessage;
	api.installInlineHook      = NoInlineHook;
	api.queryService           = QueryService;
	g_context.contextSize      = static_cast<uint32_t>(sizeof(g_context));
	g_context.abiVersion       = D2RL_PLUGIN_ABI_VERSION;
	g_context.api              = &api;
	g_context.loadScope        = D2RL::LoadScope::Mod;
	g_context.exeBase          = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
	g_context.pluginId         = "lag-finder";
	g_context.activeMod        = "TestMod";
	g_context.modDirectory     = modDir.c_str();
	g_context.pluginLogPath    = logPath.c_str();
	g_context.buildVersion     = "stand-in";

	const HMODULE dll = LoadLibraryA(argv[1]);
	if (dll == nullptr) {
		printf("cannot load %s (error %lu)\n", argv[1], GetLastError());
		return 2;
	}
	const auto getInfo = reinterpret_cast<D2RL::GetPluginInfoFn>(reinterpret_cast<void*>(GetProcAddress(dll, "D2RLoaderGetPluginInfo")));
	const auto load    = reinterpret_cast<D2RL::LoadPluginFn>(reinterpret_cast<void*>(GetProcAddress(dll, "D2RLoaderLoadPlugin")));
	const auto unload  = reinterpret_cast<D2RL::UnloadPluginFn>(reinterpret_cast<void*>(GetProcAddress(dll, "D2RLoaderUnloadPlugin")));
	if (getInfo == nullptr || load == nullptr || unload == nullptr) {
		printf("the DLL lacks a plugin export\n");
		return 2;
	}
	printf("plugin %s %s, flags %u\n", getInfo()->id, getInfo()->version, static_cast<unsigned>(getInfo()->flags));
	// 0.3.0: NativeHooks is asked for only so that "lag repair" may READ an item's server copy
	// through ItemService::editNativeItem; the NoPatch* stubs above still fail any patch.
	Check((static_cast<uint32_t>(getInfo()->flags) & static_cast<uint32_t>(D2RL::PluginFlags::Shared)) == static_cast<uint32_t>(D2RL::PluginFlags::Shared),
	      "the plugin is a shared (client + server) plugin");
	if (!load(&g_context)) Fail("D2RLoaderLoadPlugin returned false");
	Check(g_frameCallbacks.size() == 1, "one per-frame callback registered");

	const HANDLE game = CreateThread(nullptr, 0, GameThread, nullptr, 0, nullptr);

	// menus, then into a game; wait out the "just joined" window
	RunFrames(600);
	g_gameRunning = true;
	Fire(D2RL::Lifecycle::GameplayEventKind::GameJoined, 0, 0);
	Fire(D2RL::Lifecycle::GameplayEventKind::ActChanged, -1, 0);
	Fire(D2RL::Lifecycle::GameplayEventKind::LevelChanged, -1, 3);
	RunFrames(3400);

	if (full) {
		Mark("steady");
		RunFrames(1200);

		// Lag Finder's own log line takes half a second; the stall right after it must still
		// be traced (the line is written by its writer thread, not by the watcher).
		Mark("slow-log");
		g_slowLogMs = 500;
		CallPlugin(g_slowBurn, 120);
		RunFrames(150);
		CallPlugin(g_slowBurn, 120);
		RunFrames(1400);
		g_slowLogMs = 0;

		// The other plugin writes a log line and the loader waits for the disk to store it.
		Mark("disk-log");
		g_flushMs = 200;
		CallPlugin(g_slowLog, 0);
		g_flushMs = 0;
		RunFrames(400);

		Mark("plugin-burn");
		CallPlugin(g_slowBurn, 150);
		RunFrames(400);

		Mark("game-wait");
		GameWait(150);
		RunFrames(400);

		Mark("game-burn");
		GameBurn(120);
		RunFrames(400);

		Mark("game-files");
		GameFiles(140);
		RunFrames(400);

		Mark("other-thread");
		{
			const HANDLE spin = CreateThread(nullptr, 0, SpinThread, reinterpret_cast<void*>(static_cast<intptr_t>(160)), 0, nullptr);
			WaitForSingleObject(spin, INFINITE);
			CloseHandle(spin);
		}
		RunFrames(400);

		Mark("game-update");
		g_gameStallMs = 320;
		RunFrames(900);

		Mark("many");
		for (int i = 0; i < 60; ++i) {
			CallPlugin(g_slowBurn, 56);
			DrawFrame();
			Sleep(8);
			DrawFrame();
		}
		RunFrames(300);

		Mark("profile");
		Console("profile 5");
		RunFrames(6500, 3);

		Mark("hooks");
		Console("hooks");
		RunFrames(1500);
		Console("");
		RunFrames(200);
	} else {
		Mark("plugin-burn");
		CallPlugin(g_slowBurn, 150);
		RunFrames(600);
	}

	// Background Log Flush: in the full run D2RCore's FlushFileBuffers import is pointed into a
	// module of that name before the summary is written; in the timing run it is left as it is.
	if (full) {
		const HMODULE core = GetModuleHandleW(L"D2RCore.dll");
		const HMODULE blf  = LoadLibraryW((Wide(work.c_str()) + L"\\d2rloader\\plugins\\d2rl-background-log-flush.dll").c_str());
		void**        slot = core != nullptr ? FindFlushSlot(core) : nullptr;
		Check(core != nullptr && blf != nullptr && slot != nullptr, "log flush: the stand-in D2RCore and Background Log Flush are loaded");
		if (blf != nullptr && slot != nullptr) {
			DWORD old = 0;
			VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
			*slot = reinterpret_cast<void*>(GetProcAddress(blf, "StandInFlush"));
			VirtualProtect(slot, sizeof(void*), old, &old);
		}
	}

	// unload while a stall is going on
	g_deliverFrames       = false;
	const HANDLE unloader = CreateThread(nullptr, 0, Unloader, reinterpret_cast<void*>(unload), 0, nullptr);
	CallPlugin(g_slowBurn, 300);
	Check(WaitForSingleObject(unloader, 5000) == WAIT_OBJECT_0, "unload during a stall returns");
	g_stopGame = true;
	WaitForSingleObject(game, 2000);

	// --- what was written ---
	std::string spikes, summary, timeline, hooks;
	Check(ReadAll(outDir + L"\\spikes.log", spikes), "spikes.log written");
	Check(ReadAll(outDir + L"\\summary.txt", summary), "summary.txt written");
	Check(ReadAll(outDir + L"\\timeline.csv", timeline) && Count(timeline, "\n") > 3, "timeline.csv has a line a second");
	printf("----- spikes.log (first 9000 characters) -----\n%s\n----- summary.txt -----\n%s\n", spikes.substr(0, 9000).c_str(), summary.c_str());

	const std::string burn = Section(spikes, "plugin-burn");
	Check(Count(burn, "FRAME STALL") == 1, "plugin burn: one frame stall");
	if (full) {
		Check(burn.find("main cause: slow_plugin.dll (plugin)") != std::string::npos, "plugin burn: the other plugin is named as the main cause");
		Check(PercentAfter(burn, "inside a plugin's call: slow_plugin.dll ") >= 80, "plugin burn: at least 80% of the samples inside that plugin's call");
		Check(burn.find("called from D2R+0x") != std::string::npos, "plugin burn: the call chain reaches the game function that called it");
		Check(burn.find("act 1, level 3") != std::string::npos, "plugin burn: the level is given");

		Check(Count(Section(spikes, "steady"), "STALL") == 0, "steady frames: no stall");

		const std::string slowLog = Section(spikes, "slow-log");
		Check(Count(slowLog, "FRAME STALL") == 2, "slow log: both stalls written");
		Check(Count(slowLog, "main cause: slow_plugin.dll (plugin)") == 2, "slow log: the stall after a slow log line is traced too");

		const std::string diskLog = Section(spikes, "disk-log");
		Check(Count(diskLog, "FRAME STALL") == 1, "disk log: one frame stall");
		Check(diskLog.find("main cause: slow_plugin.dll writing a log line") != std::string::npos, "disk log: named as the other plugin writing a log line");
		Check(diskLog.find("waiting for the disk to store a file") != std::string::npos, "disk log: doing names the wait for the disk");

		const std::string wait = Section(spikes, "game-wait");
		Check(Count(wait, "FRAME STALL") == 1 && wait.find("mostly waiting, in D2R") != std::string::npos, "game waiting: reported as waiting, in the game");
		Check(PercentAfter(wait, "doing: waiting ") >= 70, "game waiting: at least 70% of the samples are waits");

		const std::string own = Section(spikes, "game-burn");
		Check(Count(own, "FRAME STALL") == 1 && own.find("main cause: D2R (the game)") != std::string::npos, "game burn: the game is named as the main cause");
		Check(own.find("inside a plugin's call: none") != std::string::npos, "game burn: no plugin involved");

		const std::string files = Section(spikes, "game-files");
		Check(Count(files, "FRAME STALL") == 1 && files.find("reading or writing files") != std::string::npos, "file reads: seen as reading files");

		const std::string other = Section(spikes, "other-thread");
		Check(Count(other, "FRAME STALL") == 1 && other.find("mostly waiting") != std::string::npos, "other thread: the frame thread is reported as waiting");
		const size_t others = other.find("other threads using the processor");
		Check(others != std::string::npos && other.find("slow_plugin.dll", others) != std::string::npos, "other thread: the busy thread is traced into the other plugin");

		const std::string update = Section(spikes, "game-update");
		Check(Count(update, "GAME UPDATE STALL") == 1 && Count(update, "FRAME STALL") == 0, "late game update: one game update stall, no frame stall");
		Check(update.find("main cause: slow_plugin.dll (plugin)") != std::string::npos, "late game update: the other plugin is named");

		const std::string many = Section(spikes, "many");
		printf("  many: %d frame stalls of 60\n", Count(many, "FRAME STALL"));
		Check(Count(many, "FRAME STALL") == 60, "60 stalls in a row: all 60 written");
		Check(Count(many, "main cause: slow_plugin.dll (plugin)") >= 57, "60 stalls in a row: at least 57 traced to the other plugin");

		// profile
		WIN32_FIND_DATAW found {};
		const HANDLE     find = FindFirstFileW((outDir + L"\\profile-*.txt").c_str(), &found);
		std::string      profile;
		Check(find != INVALID_HANDLE_VALUE && ReadAll(outDir + L"\\" + found.cFileName, profile), "profile file written");
		if (find != INVALID_HANDLE_VALUE) FindClose(find);
		printf("----- profile -----\n%s\n", profile.substr(0, 3000).c_str());
		Check(profile.find("processor use by thread") != std::string::npos && profile.find("slow_plugin.dll") != std::string::npos, "profile: shows the other plugin's share");
		Check(g_consoleText.find("profile finished") != std::string::npos, "profile: the console is told when it is done");

		// hooks
		Check(ReadAll(outDir + L"\\hooks.txt", hooks), "hooks.txt written");
		printf("----- hooks.txt -----\n%s\n", hooks.c_str());
		char site[64];
		snprintf(site, sizeof(site), "D2R+0x%llx (start of a function)", static_cast<unsigned long long>(g_hookRva));
		const size_t line = hooks.find(site);
		Check(line != std::string::npos, "hook map: the hooked game function is found");
		Check(line != std::string::npos && hooks.find("slow_plugin.dll", line) != std::string::npos && hooks.find("owner: plugin slow-plugin", line) != std::string::npos,
		      "hook map: it leads to the other plugin, and the loader's answer names the owner");
		Check(g_hookAsked >= 1, "hook map: the loader was asked");

		Check(g_consoleText.find("while playing") != std::string::npos && g_consoleText.find("by main cause") != std::string::npos, "console: 'lag' prints the totals");
		Check(summary.find("slow_plugin.dll (plugin)") != std::string::npos, "summary: the other plugin is in the totals");
		Check(summary.find("plugin log lines are flushed to disk in the background, by Background Log Flush") != std::string::npos,
		      "summary: says log lines are flushed by Background Log Flush when D2RCore's flush points there");
	} else {
		Check(summary.find("plugin log lines are flushed to disk on the thread that logs") != std::string::npos,
		      "summary: says log lines wait for the disk when D2RCore's flush is kernel32's");
		Check(burn.find("not traced (trace_stalls is off)") != std::string::npos, "timing only: the stall is listed without a cause");
		Check(spikes.find("samples of thread") == std::string::npos, "timing only: no thread was looked at");
	}

	printf("%s\n", g_failures == 0 ? "stand-in loader: ok" : "stand-in loader: FAILED");
	return g_failures == 0 ? 0 : 1;
}
