// Lag Finder: module table, unwind tables, stack walking and report text. No Windows calls.
#include "lag_core.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <unordered_map>

namespace lag {

const char* KindNote(Kind kind) {
	switch (kind) {
	case Kind::Game: return "the game";
	case Kind::Loader: return "D2RLoader";
	case Kind::Plugin: return "plugin";
	case Kind::Self: return "Lag Finder itself";
	case Kind::Graphics: return "graphics";
	case Kind::System: return "system library";
	default: return "other library";
	}
}

namespace {

const uint8_t* At(const Module& module, uint64_t rva, size_t size) {
	if (!module.readable || module.mem == nullptr || rva > module.size || module.size - rva < size) {
		return nullptr;
	}
	return module.mem + rva;
}

template <typename T>
bool ReadAt(const Module& module, uint64_t rva, T* out) {
	const uint8_t* from = At(module, rva, sizeof(T));
	if (from == nullptr) {
		return false;
	}
	memcpy(out, from, sizeof(T));
	return true;
}

}

// ---- images ------------------------------------------------------------------------------

bool AttachImage(Module& module) {
	module.funcs     = nullptr;
	module.funcCount = 0;
	uint16_t mz = 0, magic = 0;
	uint32_t header = 0, signature = 0, directories = 0;
	if (!ReadAt(module, 0, &mz) || mz != 0x5A4D || !ReadAt(module, 0x3c, &header) || !ReadAt(module, header, &signature) || signature != 0x4550) {
		return false;
	}
	ReadAt(module, header + 8, &module.timestamp);
	const uint64_t optional = uint64_t(header) + 24;
	if (!ReadAt(module, optional, &magic) || magic != 0x20b || !ReadAt(module, optional + 108, &directories)) {
		return false;
	}
	uint32_t rva = 0, size = 0;
	if (directories > 3 && ReadAt(module, optional + 112 + 3 * 8, &rva) && ReadAt(module, optional + 112 + 3 * 8 + 4, &size) && rva != 0 && size >= 12
	    && At(module, rva, size) != nullptr && (rva & 3) == 0) {
		const auto* funcs = reinterpret_cast<const RuntimeFunction*>(module.mem + rva);
		uint32_t    count = size / 12;
		while (count > 0 && funcs[count - 1].begin == 0) {
			--count; // padding at the end
		}
		bool sorted = true;
		for (uint32_t i = 1; i < count && sorted; ++i) {
			sorted = funcs[i - 1].begin <= funcs[i].begin;
		}
		if (sorted && count > 0) {
			module.funcs     = funcs;
			module.funcCount = count;
		}
	}
	return true;
}

void LoadExports(Module& module) {
	if (module.exportsLoaded) {
		return;
	}
	module.exportsLoaded = true;
	uint32_t header = 0, directories = 0, rva = 0, size = 0;
	if (!ReadAt(module, 0x3c, &header) || !ReadAt(module, uint64_t(header) + 24 + 108, &directories) || directories < 1) {
		return;
	}
	if (!ReadAt(module, uint64_t(header) + 24 + 112, &rva) || !ReadAt(module, uint64_t(header) + 24 + 116, &size) || rva == 0 || size < 40) {
		return;
	}
	uint32_t functionCount = 0, nameCount = 0, functions = 0, names = 0, ordinals = 0;
	if (!ReadAt(module, rva + 0x14, &functionCount) || !ReadAt(module, rva + 0x18, &nameCount) || !ReadAt(module, rva + 0x1c, &functions)
	    || !ReadAt(module, rva + 0x20, &names) || !ReadAt(module, rva + 0x24, &ordinals) || nameCount > 100000) {
		return;
	}
	for (uint32_t i = 0; i < nameCount; ++i) {
		uint32_t nameRva = 0, target = 0;
		uint16_t ordinal = 0;
		if (!ReadAt(module, uint64_t(names) + i * 4, &nameRva) || !ReadAt(module, uint64_t(ordinals) + i * 2, &ordinal) || ordinal >= functionCount
		    || !ReadAt(module, uint64_t(functions) + ordinal * 4, &target)) {
			continue;
		}
		if (target == 0 || (target >= rva && target < rva + size)) {
			continue; // forwarded to another library
		}
		std::string name;
		for (uint32_t c = 0; c < 96; ++c) {
			uint8_t byte = 0;
			if (!ReadAt(module, uint64_t(nameRva) + c, &byte) || byte == 0) {
				break;
			}
			name += static_cast<char>(byte);
		}
		if (!name.empty()) {
			module.exports.push_back({ target, name });
		}
	}
	std::sort(module.exports.begin(), module.exports.end(), [](const Export& a, const Export& b) { return a.rva < b.rva; });
}

const RuntimeFunction* LookupFunction(const Module& module, uint32_t rva) {
	if (module.funcs == nullptr || module.funcCount == 0) {
		return nullptr;
	}
	uint32_t low = 0, high = module.funcCount; // first entry with begin > rva
	while (low < high) {
		const uint32_t middle = low + (high - low) / 2;
		if (module.funcs[middle].begin <= rva) {
			low = middle + 1;
		} else {
			high = middle;
		}
	}
	if (low == 0) {
		return nullptr;
	}
	const RuntimeFunction* entry = &module.funcs[low - 1];
	return rva < entry->end ? entry : nullptr;
}

uint32_t FunctionStart(const Module& module, uint32_t rva) {
	const RuntimeFunction* entry = LookupFunction(module, rva);
	if (entry == nullptr) {
		return 0xFFFFFFFFU;
	}
	RuntimeFunction current = *entry;
	for (int level = 0; level < 8; ++level) {
		if ((current.unwind & 1) != 0) {
			if (!ReadAt(module, current.unwind & ~1U, &current)) {
				break;
			}
			continue;
		}
		uint8_t head[4] = {};
		if (!ReadAt(module, current.unwind, &head) || ((head[0] >> 3) & 4) == 0) {
			break; // not a split-off part of another function
		}
		RuntimeFunction parent {};
		if (!ReadAt(module, uint64_t(current.unwind) + 4 + ((head[2] + 1) & ~1) * 2, &parent)) {
			break;
		}
		current = parent;
	}
	return current.begin;
}

void ModuleTable::Sort() {
	std::sort(list.begin(), list.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
}

const Module* ModuleTable::Find(uint64_t address) const {
	size_t low = 0, high = list.size();
	while (low < high) {
		const size_t middle = low + (high - low) / 2;
		if (list[middle].base <= address) {
			low = middle + 1;
		} else {
			high = middle;
		}
	}
	if (low == 0) {
		return nullptr;
	}
	const Module& module = list[low - 1];
	return address - module.base < module.size ? &module : nullptr;
}

Module* ModuleTable::Find(uint64_t address) {
	return const_cast<Module*>(static_cast<const ModuleTable*>(this)->Find(address));
}

// ---- stack walking -----------------------------------------------------------------------

namespace {

bool ReadStack(const StackCopy& stack, uint64_t address, uint64_t* out) {
	if (stack.data == nullptr || address < stack.base || address - stack.base > stack.size || stack.size - (address - stack.base) < 8) {
		return false;
	}
	memcpy(out, stack.data + (address - stack.base), 8);
	return true;
}

// How many 2-byte slots an unwind code takes.
int CodeSlots(int op, int info) {
	switch (op) {
	case 1: return info != 0 ? 3 : 2; // large stack allocation
	case 4:                           // register saved at an offset
	case 6:                           // epilog marker (table version 2)
	case 8: return 2;                 // xmm register saved
	case 5:
	case 9: return 3;
	default: return 1;
	}
}

// The function is on its way out (stack released, registers popped, about to return): the
// unwind table describes the body, so follow the instructions instead.
bool TryEpilog(const Module& module, uint32_t rva, const RuntimeFunction& function, Regs& regs, const StackCopy& stack) {
	const uint8_t* code = At(module, rva, 48);
	if (code == nullptr) {
		return false;
	}
	Regs           work = regs;
	const uint8_t* p    = code;
	int            used = 0;
	if (p[0] == 0x48 && p[1] == 0x83 && p[2] == 0xC4) { // add rsp, imm8
		work.rsp += static_cast<int8_t>(p[3]);
		p += 4;
		++used;
	} else if (p[0] == 0x48 && p[1] == 0x81 && p[2] == 0xC4) { // add rsp, imm32
		int32_t value = 0;
		memcpy(&value, p + 3, 4);
		work.rsp += value;
		p += 7;
		++used;
	} else if ((p[0] == 0x48 || p[0] == 0x49) && p[1] == 0x8D && ((p[2] >> 3) & 7) == 4) { // lea rsp, [reg+n]
		const int mod = p[2] >> 6, rm = p[2] & 7;
		if (rm == 4 || mod == 0 || mod == 3) {
			return false;
		}
		const int reg = rm | ((p[0] & 1) << 3);
		if (mod == 1) {
			work.rsp = work.gpr[reg] + static_cast<int8_t>(p[3]);
			p += 4;
		} else {
			int32_t value = 0;
			memcpy(&value, p + 3, 4);
			work.rsp = work.gpr[reg] + value;
			p += 7;
		}
		++used;
	}
	for (int i = 0; i < 10; ++i) { // pop reg ...
		int reg = -1;
		if (p[0] >= 0x58 && p[0] <= 0x5F) {
			reg = p[0] - 0x58;
			p += 1;
		} else if (p[0] == 0x41 && p[1] >= 0x58 && p[1] <= 0x5F) {
			reg = p[1] - 0x58 + 8;
			p += 2;
		} else {
			break;
		}
		uint64_t value = 0;
		if (!ReadStack(stack, work.rsp, &value)) {
			return false;
		}
		work.gpr[reg] = value;
		work.rsp += 8;
		++used;
	}
	bool leaves = p[0] == 0xC3 || p[0] == 0xC2 || (p[0] == 0xF3 && p[1] == 0xC3); // ret
	if (!leaves && used > 0) {
		// a jump to another function once the frame is gone
		const uint64_t at = uint64_t(rva) + static_cast<uint64_t>(p - code);
		if (p[0] == 0xE9) {
			int32_t rel = 0;
			memcpy(&rel, p + 1, 4);
			const uint64_t target = at + 5 + static_cast<int64_t>(rel);
			leaves                = target < function.begin || target >= function.end;
		} else if (p[0] == 0xEB) {
			const uint64_t target = at + 2 + static_cast<int64_t>(static_cast<int8_t>(p[1]));
			leaves                = target < function.begin || target >= function.end;
		} else if ((p[0] == 0xFF && p[1] == 0x25) || (p[0] == 0x48 && p[1] == 0xFF && (p[2] & 0x38) == 0x20)) {
			leaves = true;
		}
	}
	uint64_t caller = 0;
	if (!leaves || !ReadStack(stack, work.rsp, &caller)) {
		return false;
	}
	work.rip = caller;
	work.rsp += 8;
	regs = work;
	return true;
}

// Moves regs from a function to its caller. first: regs.rip is where the thread really is
// (later frames hold return addresses; the call is the instruction before).
bool Step(const ModuleTable& modules, Regs& regs, const StackCopy& stack, bool first) {
	const uint64_t         look     = first ? regs.rip : regs.rip - 1;
	const Module*          module   = modules.Find(look);
	const RuntimeFunction* function = module != nullptr ? LookupFunction(*module, static_cast<uint32_t>(look - module->base)) : nullptr;
	if (function == nullptr) {
		// No entry: a function that never moves the stack pointer; the caller is on top.
		uint64_t caller = 0;
		if (!ReadStack(stack, regs.rsp, &caller)) {
			return false;
		}
		regs.rip = caller;
		regs.rsp += 8;
		return true;
	}
	const uint32_t  rva      = static_cast<uint32_t>(look - module->base);
	RuntimeFunction current  = *function;
	bool            primary  = true;
	for (int level = 0; level < 8; ++level) {
		if ((current.unwind & 1) != 0) {
			if (!ReadAt(*module, current.unwind & ~1U, &current)) {
				return false;
			}
			continue;
		}
		uint8_t head[4] = {};
		if (!ReadAt(*module, current.unwind, &head)) {
			return false;
		}
		const int version = head[0] & 7, flags = head[0] >> 3, prolog = head[1], count = head[2], frameReg = head[3] & 15, frameOffset = head[3] >> 4;
		if (version != 1 && version != 2) {
			return false;
		}
		const uint8_t* codes = At(*module, uint64_t(current.unwind) + 4, static_cast<size_t>(count) * 2 + 2);
		if (codes == nullptr) {
			return false;
		}
		const uint32_t offset   = rva - current.begin;
		const bool     inProlog = primary && rva >= current.begin && offset < static_cast<uint32_t>(prolog);
		if (primary && first && !inProlog && TryEpilog(*module, rva, current, regs, stack)) {
			return true;
		}
		uint64_t frame = regs.rsp;
		if (frameReg != 0) {
			bool established = !inProlog;
			for (int i = 0; inProlog && i < count; i += CodeSlots(codes[i * 2 + 1] & 15, codes[i * 2 + 1] >> 4)) {
				if ((codes[i * 2 + 1] & 15) == 3 && codes[i * 2] <= offset) {
					established = true;
				}
			}
			if (established) {
				frame = regs.gpr[frameReg] - static_cast<uint64_t>(frameOffset) * 16;
			}
		}
		for (int i = 0; i < count;) {
			const int codeOffset = codes[i * 2], op = codes[i * 2 + 1] & 15, info = codes[i * 2 + 1] >> 4;
			const int slots = CodeSlots(op, info);
			if (i + slots > count) {
				return false;
			}
			if (!(inProlog && static_cast<uint32_t>(codeOffset) > offset)) {
				uint16_t small = 0;
				uint32_t large = 0;
				if (slots >= 2) {
					memcpy(&small, codes + (i + 1) * 2, 2);
				}
				if (slots >= 3) {
					memcpy(&large, codes + (i + 1) * 2, 4);
				}
				uint64_t value = 0;
				switch (op) {
				case 0: // push reg
					if (!ReadStack(stack, regs.rsp, &value)) {
						return false;
					}
					regs.gpr[info] = value;
					regs.rsp += 8;
					break;
				case 1: // sub rsp, large
					regs.rsp += info != 0 ? uint64_t(large) : uint64_t(small) * 8;
					break;
				case 2: // sub rsp, small
					regs.rsp += uint64_t(info) * 8 + 8;
					break;
				case 3: // frame pointer set
					regs.rsp = frame;
					break;
				case 4: // mov [rsp+n], reg
					if (ReadStack(stack, frame + uint64_t(small) * 8, &value)) {
						regs.gpr[info] = value;
					}
					break;
				case 5:
					if (ReadStack(stack, frame + large, &value)) {
						regs.gpr[info] = value;
					}
					break;
				case 10: { // interrupt frame
					uint64_t ip = 0, sp = 0;
					if (info != 0) {
						regs.rsp += 8;
					}
					if (!ReadStack(stack, regs.rsp, &ip) || !ReadStack(stack, regs.rsp + 24, &sp)) {
						return false;
					}
					regs.rip = ip;
					regs.rsp = sp;
					return true;
				}
				default: // xmm saves and epilog markers do not matter for a call chain
					break;
				}
			}
			i += slots;
		}
		if ((flags & 4) == 0) {
			break;
		}
		// a split-off part: carry on with the unwind codes of the function it belongs to
		if (!ReadAt(*module, uint64_t(current.unwind) + 4 + ((count + 1) & ~1) * 2, &current)) {
			return false;
		}
		primary = false;
	}
	uint64_t caller = 0;
	if (!ReadStack(stack, regs.rsp, &caller)) {
		return false;
	}
	regs.rip = caller;
	regs.rsp += 8;
	return true;
}

}

void Unwind(const ModuleTable& modules, Regs regs, const StackCopy& stack, Sample& sample) {
	sample.depth                 = 0;
	sample.pc[sample.depth++]    = regs.rip;
	bool first                   = true;
	while (sample.depth < kMaxDepth) {
		const uint64_t before = regs.rsp;
		if (!Step(modules, regs, stack, first)) {
			break;
		}
		first = false;
		if (regs.rip < 0x10000 || regs.rsp <= before) {
			break;
		}
		sample.pc[sample.depth++] = regs.rip;
		if (modules.Find(regs.rip - 1) == nullptr) {
			break; // a caller outside every module: nothing to follow it with
		}
	}
}

// ---- reports -----------------------------------------------------------------------------

namespace {

struct Place {
	const Module* module = nullptr;
	std::string   label;
	uint64_t      start = 0; // address of the start of the function (or the address itself)
};

Place Resolve(ModuleTable& modules, uint64_t address, bool callSite) {
	Place          place;
	const uint64_t look = callSite ? address - 1 : address;
	Module*        module = modules.Find(look);
	char           text[200];
	place.start = look;
	if (module == nullptr) {
		snprintf(text, sizeof(text), "(no module) 0x%llx", static_cast<unsigned long long>(address));
		place.label = text;
		return place;
	}
	place.module         = module;
	const uint32_t rva   = static_cast<uint32_t>(look - module->base);
	const uint32_t start = FunctionStart(*module, rva);
	if (start != 0xFFFFFFFFU) {
		place.start = module->base + start;
	}
	if (module->kind != Kind::Game) {
		LoadExports(*module);
		const auto next = std::upper_bound(module->exports.begin(), module->exports.end(), rva, [](uint32_t value, const Export& e) { return value < e.rva; });
		if (next != module->exports.begin()) {
			const Export& nearest = *(next - 1);
			if ((start != 0xFFFFFFFFU && nearest.rva == start) || (start == 0xFFFFFFFFU && rva - nearest.rva < 0x60)) {
				place.label = module->name + "!" + nearest.name;
				return place;
			}
		}
	}
	snprintf(text, sizeof(text), "%s+0x%x", module->name.c_str(), start != 0xFFFFFFFFU ? start : static_cast<uint32_t>(address - module->base));
	place.label = text;
	return place;
}

enum class Doing { Running, Waiting, Files, Disk, Memory, Count };

const char* DoingText(Doing doing) {
	switch (doing) {
	case Doing::Waiting: return "waiting";
	case Doing::Files: return "reading or writing files";
	case Doing::Disk: return "waiting for the disk to store a file";
	case Doing::Memory: return "asking the system for memory";
	default: return "running";
	}
}

bool Has(const std::string& text, std::initializer_list<const char*> words) {
	for (const char* word : words) {
		if (text.find(word) != std::string::npos) {
			return true;
		}
	}
	return false;
}

Doing Classify(const Place& top) {
	if (top.module == nullptr || (top.module->kind != Kind::System && top.module->kind != Kind::Graphics)) {
		return Doing::Running;
	}
	const size_t mark = top.label.find('!');
	if (mark == std::string::npos) {
		return Doing::Running;
	}
	const std::string name = top.label.substr(mark + 1);
	if (Has(name, { "WaitFor", "DelayExecution", "WaitOnAddress", "RemoveIoCompletion", "YieldExecution", "SignalAndWait", "MsgWait", "GetMessage", "WaitMessage",
	                "SleepConditionVariable", "WaitForAlert" })) {
		return Doing::Waiting;
	}
	// A flush makes the caller wait until the disk has stored the file, which can take far
	// longer than writing it did.
	if (Has(name, { "FlushBuffersFile", "FlushFileBuffers" })) {
		return Doing::Disk;
	}
	if (Has(name, { "ReadFile", "WriteFile", "CreateFile", "OpenFile", "QueryDirectoryFile", "QueryAttributesFile", "QueryFullAttributesFile", "QueryInformationFile",
	                "SetInformationFile", "CreateSection", "MapViewOfSection", "UnmapViewOfSection", "FsControlFile", "QueryVolumeInformationFile" })) {
		return Doing::Files;
	}
	if (Has(name, { "AllocateVirtualMemory", "FreeVirtualMemory", "ProtectVirtualMemory" })) {
		return Doing::Memory;
	}
	return Doing::Running;
}

using Tally = std::map<std::string, double>; // weighted: ms of time, or a count when every sample weighs 1

std::vector<std::pair<std::string, double>> Ranked(const Tally& tally) {
	std::vector<std::pair<std::string, double>> out(tally.begin(), tally.end());
	std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
	return out;
}

void Append(std::string& out, const char* format, ...) __attribute__((format(printf, 2, 3)));
void Append(std::string& out, const char* format, ...) {
	char    text[600];
	va_list args;
	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	out += text;
}

}

std::string Describe(ModuleTable& modules, uint64_t address, bool callSite) {
	return Resolve(modules, address, callSite).label;
}

std::string DescribeSamples(ModuleTable& modules, const Sample* samples, size_t count, const char* indent, Blame* blame) {
	std::string out;
	if (blame != nullptr) {
		*blame = Blame {};
	}
	if (count == 0) {
		return out;
	}
	std::unordered_map<uint64_t, Place> cache;
	const auto place = [&](uint64_t address, bool callSite) -> const Place& {
		const uint64_t key = address * 2 + (callSite ? 1 : 0);
		auto           it  = cache.find(key);
		if (it == cache.end()) {
			it = cache.emplace(key, Resolve(modules, address, callSite)).first;
		}
		return it->second;
	};
	const auto isLogWriter = [&](uint64_t start) {
		return std::find(modules.logWriters.begin(), modules.logWriters.end(), start) != modules.logWriters.end();
	};

	// Every sample counts for the time it stands for. When no sample carries a time, each
	// counts as 1 and the shares are shares of the samples, as before.
	bool timed = false;
	for (size_t s = 0; s < count; ++s) {
		timed = timed || samples[s].weight > 0;
	}
	const auto weightOf = [&](const Sample& sample) -> double {
		return timed ? std::max(0.01, static_cast<double>(sample.weight)) : 1.0;
	};

	double                      doing[static_cast<int>(Doing::Count)] = {};
	Tally                       owners, plugins, functions, systemTops, chains, disk;
	std::map<std::string, int>  chainSamples;
	std::map<std::string, Tally> fullChains; // per group: its full chains past the first 8 frames
	std::map<std::string, double> diskLongest;
	std::map<std::string, Kind> ownerKind;
	double                      total = 0;
	for (size_t s = 0; s < count; ++s) {
		const Sample& sample = samples[s];
		if (sample.depth == 0) {
			continue;
		}
		const double w = weightOf(sample);
		total += w;
		const Place& top     = place(sample.pc[0], false);
		const Doing  activity = Classify(top);
		doing[static_cast<int>(activity)] += w;
		int  owner = -1, plugin = -1;
		bool logLine = false;
		for (int i = 0; i < sample.depth; ++i) {
			const Place& at = place(sample.pc[i], i != 0);
			if (isLogWriter(at.start)) {
				logLine = true;
			}
			if (at.module == nullptr || at.module->kind == Kind::System) {
				continue;
			}
			if (owner < 0) {
				owner = i;
			}
			if (at.module->kind == Kind::Plugin) {
				// The first plugin outwards is the one whose call this is. A log writer counts
				// only below it (called by it); one further out is not this plugin's line.
				plugin = i;
				break;
			}
		}
		if (owner < 0) {
			owners["system libraries only"] += w;
			ownerKind["system libraries only"] = Kind::System;
			functions[top.label] += w;
		} else {
			const Place& at = place(sample.pc[owner], owner != 0);
			owners[at.module->name] += w;
			ownerKind[at.module->name] = at.module->kind;
			functions[at.label] += w;
			// Samples are grouped by their first 8 frames (deeper callers vary more and would
			// split the groups); each group also keeps its full chains, all frames the look
			// copied, and the most common of those is the one printed.
			std::string chain = at.label;
			std::string full;
			for (int i = owner + 1, shown = 1; i < sample.depth; ++i) {
				const Place& caller = place(sample.pc[i], true);
				if (caller.module != nullptr && caller.module->kind == Kind::System) {
					continue;
				}
				if (shown < 8) {
					chain += "\n";
					chain += caller.label;
				} else {
					full += "\n";
					full += caller.label;
				}
				++shown;
			}
			chains[chain] += w;
			++chainSamples[chain];
			fullChains[chain][full] += w;
		}
		if (owner != 0) {
			systemTops[top.label] += w;
		}
		std::string who;
		if (plugin >= 0) {
			who = place(sample.pc[plugin], plugin != 0).module->name;
			plugins[who] += w;
		} else if (owner >= 0) {
			who = place(sample.pc[owner], owner != 0).module->name;
		}
		// Waiting for the disk: a flush, or any file call made while writing a log line.
		if (activity == Doing::Disk || (logLine && activity == Doing::Files)) {
			std::string key = who.empty() ? std::string("a system library") : who;
			key += logLine ? " writing a log line" : " writing a file";
			disk[key] += w;
			diskLongest[key] = std::max(diskLongest[key], static_cast<double>(sample.stuckMs));
		}
	}
	if (total <= 0) {
		return out;
	}
	const char* unit = timed ? "of the time" : "of the samples";

	Append(out, "%sdoing:", indent);
	bool any = false;
	for (int i = 0; i < static_cast<int>(Doing::Count); ++i) {
		if (doing[i] > 0) {
			Append(out, "%s %s %.0f%%", any ? "," : "", DoingText(static_cast<Doing>(i)), 100.0 * doing[i] / total);
			any = true;
		}
	}
	out += "\n";

	const auto rankedOwners = Ranked(owners);
	Append(out, "%scode running (innermost module that is not a system library):\n", indent);
	for (size_t i = 0; i < rankedOwners.size() && i < 6; ++i) {
		const Kind kind = ownerKind[rankedOwners[i].first];
		Append(out, "%s   %3.0f%%  %s", indent, 100.0 * rankedOwners[i].second / total, rankedOwners[i].first.c_str());
		if (kind != Kind::Game && kind != Kind::System) {
			Append(out, "  [%s]", KindNote(kind));
		}
		out += "\n";
	}

	const auto rankedPlugins = Ranked(plugins);
	if (!rankedPlugins.empty()) {
		Append(out, "%sinside a plugin's call:", indent);
		for (size_t i = 0; i < rankedPlugins.size() && i < 4; ++i) {
			Append(out, "%s %s %.0f%%", i != 0 ? "," : "", rankedPlugins[i].first.c_str(), 100.0 * rankedPlugins[i].second / total);
		}
		out += "\n";
	} else {
		Append(out, "%sinside a plugin's call: none %s\n", indent, unit);
	}

	const auto rankedFunctions = Ranked(functions);
	Append(out, "%shottest functions:\n", indent);
	for (size_t i = 0; i < rankedFunctions.size() && i < 8; ++i) {
		if (i >= 3 && rankedFunctions[i].second * 50 < total) {
			break; // under 2%
		}
		Append(out, "%s   %3.0f%%  %s\n", indent, 100.0 * rankedFunctions[i].second / total, rankedFunctions[i].first.c_str());
	}

	const auto rankedTops = Ranked(systemTops);
	if (!rankedTops.empty()) {
		Append(out, "%ssystem calls they were in:", indent);
		for (size_t i = 0; i < rankedTops.size() && i < 4; ++i) {
			Append(out, "%s %s %.0f%%", i != 0 ? "," : "", rankedTops[i].first.c_str(), 100.0 * rankedTops[i].second / total);
		}
		out += "\n";
	}

	const auto rankedDisk = Ranked(disk);
	if (!rankedDisk.empty()) {
		Append(out, "%swaiting for the disk:", indent);
		for (size_t i = 0; i < rankedDisk.size() && i < 3; ++i) {
			Append(out, "%s %s %.0f%%", i != 0 ? "," : "", rankedDisk[i].first.c_str(), 100.0 * rankedDisk[i].second / total);
			if (diskLongest[rankedDisk[i].first] >= 1) {
				Append(out, " (one wait of %.0f ms)", diskLongest[rankedDisk[i].first]);
			}
		}
		out += "\n";
	}

	const auto rankedChains = Ranked(chains);
	for (size_t i = 0; i < rankedChains.size() && i < 2; ++i) {
		if (i == 1 && rankedChains[i].second * 5 < rankedChains[0].second) {
			break;
		}
		const int n = chainSamples[rankedChains[i].first];
		if (timed) {
			Append(out, "%s%s call chain (%.0f%% of the time, %d of %u samples):\n", indent, i == 0 ? "most common" : "next most common", 100.0 * rankedChains[i].second / total, n,
			       static_cast<unsigned>(count));
		} else {
			Append(out, "%s%s call chain (%d of %u samples):\n", indent, i == 0 ? "most common" : "next most common", n, static_cast<unsigned>(count));
		}
		// the group's most common full chain: its first 8 frames, then the deeper ones
		const auto         deeper = Ranked(fullChains[rankedChains[i].first]);
		const std::string  chain  = rankedChains[i].first + (deeper.empty() ? std::string() : deeper[0].first);
		size_t             from  = 0;
		bool               head  = true;
		while (from <= chain.size()) {
			const size_t end = chain.find('\n', from);
			const std::string line = chain.substr(from, end == std::string::npos ? std::string::npos : end - from);
			Append(out, "%s   %s%s\n", indent, head ? "" : "  called from ", line.c_str());
			head = false;
			if (end == std::string::npos) {
				break;
			}
			from = end + 1;
		}
	}

	if (blame != nullptr) {
		blame->waiting = doing[static_cast<int>(Doing::Waiting)] / total;
		if (!rankedDisk.empty() && rankedDisk[0].second * 10 >= total * 4) {
			const std::string& key  = rankedDisk[0].first;
			const bool         line = key.size() > 19 && key.compare(key.size() - 19, 19, " writing a log line") == 0;
			blame->label            = key;
			blame->kindNote         = "disk";
			blame->share            = rankedDisk[0].second / total;
			char text[400];
			snprintf(text, sizeof(text), "%s: %s (%.0f%% %s", key.c_str(),
			         line ? "the loader stores every log line on the disk before it goes on, and the game waited for that"
			              : "the game waited for the disk to store it",
			         blame->share * 100, unit);
			blame->disk = text;
			if (diskLongest[key] >= 1) {
				snprintf(text, sizeof(text), "; one wait for the disk took %.0f ms", diskLongest[key]);
				blame->disk += text;
			}
			blame->disk += ")";
		} else if (!rankedPlugins.empty() && rankedPlugins[0].second * 10 >= total * 4) {
			blame->label    = rankedPlugins[0].first;
			blame->kindNote = KindNote(Kind::Plugin);
			blame->share    = rankedPlugins[0].second / total;
		} else if (!rankedOwners.empty()) {
			blame->label    = rankedOwners[0].first;
			blame->kindNote = KindNote(ownerKind[rankedOwners[0].first]);
			blame->share    = rankedOwners[0].second / total;
		}
	}
	return out;
}

// ---- the client's unit table -------------------------------------------------------------

void FindUnitWalkers(const uint8_t* code, size_t size, uint32_t codeRva, std::vector<UnitWalker>& out) {
	static const uint8_t head[] = { 0x48, 0x8b, 0xf1, 0x48, 0x8d, 0x3d };
	if (size < 48) {
		return;
	}
	for (size_t i = 0; i + 48 <= size; ++i) {
		if (code[i] != 0x48 || memcmp(code + i, head, sizeof(head)) != 0) {
			continue;
		}
		const uint8_t* p = code + i + 3; // lea rdi,[rip+a]
		if (p[7] != 0x48 || p[8] != 0x8d || p[9] != 0x2d) {
			continue; // lea rbp,[rip+b]
		}
		static const uint8_t walk[] = { 0x48, 0x8b, 0x0f, 0x48, 0x85, 0xc9, 0x74 };
		if (memcmp(p + 14, walk, sizeof(walk)) != 0) {
			continue;
		}
		int32_t a, b;
		memcpy(&a, p + 3, 4);
		memcpy(&b, p + 10, 4);
		const int64_t first = static_cast<int64_t>(codeRva) + static_cast<int64_t>(i) + 3 + 7 + a;
		const int64_t end   = static_cast<int64_t>(codeRva) + static_cast<int64_t>(i) + 3 + 14 + b;
		if (first <= 0 || end - first != 0x400) {
			continue;
		}
		// mov rbx,[rcx+next]; call rsi - right after the je, maybe after a 3-byte nop
		const uint8_t* q = p + 14 + sizeof(walk) + 1;
		for (int skip = 0; skip <= 8; ++skip, ++q) {
			if (q[0] == 0x48 && q[1] == 0x8b && q[2] == 0x99 && q[7] == 0xff && q[8] == 0xd6) {
				uint32_t next;
				memcpy(&next, q + 3, 4);
				if (next < 0x1000 && (next & 7) == 0) {
					out.push_back({ static_cast<uint32_t>(first), next });
				}
				break;
			}
		}
	}
}

UnitTable PickUnitTable(const std::vector<UnitWalker>& walkers) {
	UnitTable best;
	for (const UnitWalker& base : walkers) {
		UnitTable candidate { base.table, base.next, 0 };
		bool      typeOne = false;
		for (const UnitWalker& other : walkers) {
			if (other.next != base.next || other.table < base.table || (other.table - base.table) % 0x400 != 0 || other.table - base.table >= 8 * 0x400) {
				continue;
			}
			++candidate.seen;
			typeOne = typeOne || other.table - base.table == 0x400;
		}
		// type 0 is the lowest one that has a type 1 next to it
		if (typeOne && candidate.seen >= 3 && (best.rva == 0 || candidate.seen > best.seen || (candidate.seen == best.seen && candidate.rva < best.rva))) {
			best = candidate;
		}
	}
	return best;
}

}
