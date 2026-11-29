// Lag Finder: the part that does not need Windows.
//
//  * a table of the code modules in the process (the game, plugins, system libraries);
//  * finding the function an address belongs to, from the module's own unwind tables;
//  * walking a copied stack back through its callers (same tables);
//  * turning a pile of stack samples into the text of a report.
//
// plugin.cpp fills these in from the live process. The tests fill them in from an image dump.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace lag {

enum class Kind : uint8_t {
	Game,     // D2R itself
	Loader,   // D2RLoader's own libraries (D2RCore.dll ...)
	Plugin,   // a D2RLoader plugin
	Self,     // this plugin
	Graphics, // Direct3D / Vulkan layers
	System,   // Windows / Wine libraries
	Other,    // anything else (Steam, overlays ...)
};

const char* KindNote(Kind kind); // "plugin", "graphics", ... ("" for the game)

// One entry of a module's unwind table (.pdata), exactly as stored in the image.
struct RuntimeFunction {
	uint32_t begin;
	uint32_t end;
	uint32_t unwind;
};

struct Export {
	uint32_t    rva;
	std::string name;
};

struct Module {
	uint64_t               base = 0;       // where the code runs
	uint64_t               size = 0;
	const uint8_t*         mem  = nullptr; // where the image can be read (the same place, inside the process)
	std::string            name;           // file name, as reports show it
	Kind                   kind      = Kind::Other;
	bool                   readable  = false; // the whole image may be read
	const RuntimeFunction* funcs     = nullptr;
	uint32_t               funcCount = 0;
	uint32_t               timestamp = 0;
	bool                   exportsLoaded = false;
	std::vector<Export>    exports;
};

// Reads the image's headers (needs mem, size and readable set). Finds the unwind table.
// Returns false when the memory does not hold a 64-bit image.
bool AttachImage(Module& module);
void LoadExports(Module& module);

// Function entry holding this address, or null.
const RuntimeFunction* LookupFunction(const Module& module, uint32_t rva);
// Start of the whole function (follows the links from a function's split-off parts).
// 0xFFFFFFFF when the module has no entry for the address.
uint32_t FunctionStart(const Module& module, uint32_t rva);

struct ModuleTable {
	std::vector<Module> list; // sorted by base
	// Start addresses of the loader's log functions (the ones a plugin calls to write a log
	// line). A sample whose call chain passes through one is a plugin writing to its log.
	std::vector<uint64_t> logWriters;
	void                Sort();
	const Module*       Find(uint64_t address) const;
	Module*             Find(uint64_t address);
};

// ---- stack walking ---------------------------------------------------------------------

constexpr int kMaxDepth = 24;

struct Regs {
	uint64_t rip = 0;
	uint64_t rsp = 0;
	uint64_t gpr[16] = {}; // rax rcx rdx rbx rsp rbp rsi rdi r8..r15
};

// A copy of the top of a thread's stack: data[0] is the byte that was at address `base`.
struct StackCopy {
	uint64_t       base = 0;
	const uint8_t* data = nullptr;
	size_t         size = 0;
};

// One observation of a thread: where it was (pc[0]) and who called that (pc[1] ...).
struct Sample {
	uint16_t depth = 0;
	// The time in ms this look stands for: the time since the look before it. Reports weigh
	// every sample by it, so a look that had to wait 400 ms counts for those 400 ms.
	// 0 means "the same as the others" (counts as 1).
	float    weight  = 0;
	// How long the look waited for the thread to come back from a system call before it could
	// be paused (0 when it did not have to wait).
	float    stuckMs = 0;
	uint64_t pc[kMaxDepth] = {};
};

// Fills sample from the registers and the stack copy. Only reads the copy and the modules.
void Unwind(const ModuleTable& modules, Regs regs, const StackCopy& stack, Sample& sample);

// ---- reports ---------------------------------------------------------------------------

// "D2R+0x406550", "d2rl-x.dll+0x1a2c0", "ntdll.dll!NtReadFile", "(no module) 0x7f..."
// Addresses inside a known function are shown as that function's start.
// callSite: the address is a return address (the call is the instruction before it).
std::string Describe(ModuleTable& modules, uint64_t address, bool callSite);

struct Blame {
	std::string label;        // short name of the main cause, for the session totals
	std::string kindNote;     // "plugin", "game", "disk", ...
	double      share = 0;    // 0-1, how much of the time it explains
	double      waiting = 0;  // 0-1, share of the time spent waiting
	// Set when waiting for the disk explains most of the time: the whole main-cause line,
	// for example "d2rl-x.dll writing a log line: ...".
	std::string disk;
};

// Text block describing a set of samples of one thread. Lines are indented by `indent`.
std::string DescribeSamples(ModuleTable& modules, const Sample* samples, size_t count, const char* indent, Blame* blame);

// ---- the client's unit table -------------------------------------------------------------

// The game has one small function per unit type that walks that type's 128 hash buckets:
//     mov rsi,rcx; lea rdi,[rip+first bucket]; lea rbp,[rip+end]; mov rcx,[rdi]; test rcx,rcx;
//     je ..; (nop); mov rbx,[rcx+next]; call rsi
// FindUnitWalkers lists them in `code` (which starts at image offset codeRva).
struct UnitWalker {
	uint32_t table = 0; // image offset of the type's first bucket
	uint32_t next  = 0; // offset of the "next unit" pointer in a unit
};
void FindUnitWalkers(const uint8_t* code, size_t size, uint32_t codeRva, std::vector<UnitWalker>& out);

struct UnitTable {
	uint32_t rva  = 0; // image offset of type 0's buckets; type n is at rva + n * 0x400
	uint32_t next = 0;
	int      seen = 0; // walkers that agree
};
// The table the walkers agree on: at least three of them, 0x400 apart, same next offset.
// rva == 0 when they do not agree.
UnitTable PickUnitTable(const std::vector<UnitWalker>& walkers);

}
