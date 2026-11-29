// Native check of lag_core against a real game image dump (file offset == address offset).
//
//   core_test <image dump>
//
// 1. the unwind table is found and function lookups give the known function starts;
// 2. every function in the image can be stepped out of, from several places inside it,
//    without reading outside the image or the stack copy;
// 3. a made-up set of samples comes out as the expected report.
#include <algorithm>
#include "../lag_core.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

int g_failed = 0;
void Check(bool ok, const char* what) {
	printf("  %s: %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok) ++g_failed;
}

int main(int argc, char** argv) {
	if (argc < 2) {
		printf("usage: core_test <image dump>\n");
		return 2;
	}
	FILE* file = fopen(argv[1], "rb");
	if (file == nullptr) {
		printf("cannot open %s\n", argv[1]);
		return 2;
	}
	fseek(file, 0, SEEK_END);
	const long size = ftell(file);
	fseek(file, 0, SEEK_SET);
	std::vector<uint8_t> image(static_cast<size_t>(size));
	if (fread(image.data(), 1, image.size(), file) != image.size()) {
		printf("cannot read %s\n", argv[1]);
		return 2;
	}
	fclose(file);

	lag::ModuleTable table;
	{
		lag::Module game;
		game.base     = 0x140000000ULL;
		game.size     = image.size();
		game.mem      = image.data();
		game.name     = "D2R";
		game.kind     = lag::Kind::Game;
		game.readable = true;
		Check(lag::AttachImage(game), "the dump is read as a 64-bit image");
		printf("  image time stamp %08x, %u unwind entries\n", game.timestamp, game.funcCount);
		Check(game.funcCount > 100000, "unwind table found");
		table.list.push_back(game);

		lag::Module plugin; // a module with no image behind it
		plugin.base = 0x7ff000000000ULL;
		plugin.size = 0x100000;
		plugin.name = "d2rl-example.dll";
		plugin.kind = lag::Kind::Plugin;
		table.list.push_back(plugin);
		lag::Module system;
		system.base = 0x6ff000000000ULL;
		system.size = 0x100000;
		system.name = "ntdll.dll";
		system.kind = lag::Kind::System;
		table.list.push_back(system);
		table.Sort();
	}
	const lag::Module& game = *table.Find(0x140000000ULL + 0x1000);

	// 1. known function starts (from the notes for image 6ab3782c)
	if (game.timestamp == 0x6ab3782c) {
		for (const uint32_t start : { 0x406550U, 0x492cf0U, 0x44db20U, 0x595f80U, 0x7cb830U }) {
			const lag::RuntimeFunction* entry = lag::LookupFunction(game, start);
			char what[96];
			snprintf(what, sizeof(what), "0x%x is the start of a function", start);
			Check(entry != nullptr && entry->begin == start, what);
			snprintf(what, sizeof(what), "an address inside 0x%x maps back to it", start);
			Check(lag::FunctionStart(game, start + 9) == start, what);
		}
		Check(lag::Describe(table, 0x140000000ULL + 0x406550 + 20, false) == "D2R+0x406550", "address text names the function start");
	} else {
		printf("  (another image: the known-address checks are skipped)\n");
	}
	Check(lag::Describe(table, 0x7ff000000000ULL + 0x1234, false) == "d2rl-example.dll+0x1234", "a module without tables is shown by offset");
	Check(lag::Describe(table, 0x1234567, false).rfind("(no module)", 0) == 0, "an address outside every module says so");

	// 2. step out of every function from several places
	std::vector<uint8_t> stackBytes(1 << 20);
	const uint64_t       stackBase = 0x10000000ULL;
	const uint64_t       planted   = 0x7ff000000000ULL + 0x4444; // every "return address" on this stack
	for (size_t i = 0; i + 8 <= stackBytes.size(); i += 8) {
		memcpy(stackBytes.data() + i, &planted, 8);
	}
	const lag::StackCopy stack { stackBase, stackBytes.data(), stackBytes.size() };
	size_t walked = 0, reached = 0, split = 0, version2 = 0;
	for (uint32_t i = 0; i < game.funcCount; ++i) {
		const lag::RuntimeFunction& f = game.funcs[i];
		if (f.begin >= f.end || f.end > game.size) {
			continue;
		}
		if (lag::FunctionStart(game, f.begin) != f.begin) {
			++split;
		}
		if ((f.unwind & 1) == 0 && f.unwind < game.size && (game.mem[f.unwind] & 7) == 2) {
			++version2;
		}
		for (const uint32_t at : { f.begin, f.begin + 1, f.begin + (f.end - f.begin) / 2, f.end - 1 }) {
			lag::Regs regs;
			regs.rip = game.base + at;
			regs.rsp = stackBase + 64;
			for (uint64_t& r : regs.gpr) {
				r = stackBase + 4096; // a frame pointer somewhere sensible
			}
			lag::Sample sample;
			lag::Unwind(table, regs, stack, sample);
			++walked;
			if (sample.depth >= 2 && sample.pc[1] == planted) {
				++reached;
			}
		}
	}
	printf("  %zu walks over %u functions: %zu reached the caller (%.2f%%); %zu split-off parts; %zu entries use table version 2\n", walked, game.funcCount, reached,
	       100.0 * reached / (walked ? walked : 1), split, version2);
	Check(walked > 400000 && reached * 100 >= walked * 97, "at least 97% of the walks reach the caller");

	// 3. report text
	std::vector<lag::Sample> samples;
	const auto add = [&](std::initializer_list<uint64_t> pcs, int times) {
		lag::Sample s;
		for (const uint64_t pc : pcs) {
			s.pc[s.depth++] = pc;
		}
		for (int i = 0; i < times; ++i) {
			samples.push_back(s);
		}
	};
	const uint64_t G = 0x140000000ULL, P = 0x7ff000000000ULL, S = 0x6ff000000000ULL;
	add({ P + 0x1a2c0, P + 0x3310, G + 0x406550 + 30 }, 70);            // the plugin, called by the game
	add({ S + 0x500, G + 0x492cf0 + 12, P + 0x3310, G + 0x406550 + 30 }, 10); // system < game < plugin < game
	add({ G + 0x7cb830 + 4, G + 0x406550 + 30 }, 20);                   // the game on its own
	lag::Blame        blame;
	const std::string text = lag::DescribeSamples(table, samples.data(), samples.size(), "  ", &blame);
	printf("%s", text.c_str());
	Check(blame.label == "d2rl-example.dll" && blame.share > 0.79 && blame.share < 0.81, "the plugin is blamed for 80% (its own code and what it called)");
	Check(text.find(" 70%  d2rl-example.dll  [plugin]") != std::string::npos, "the plugin's own code is 70%");
	Check(text.find(" 30%  D2R") != std::string::npos, "the game's code is 30%");
	if (game.timestamp == 0x6ab3782c) {
		Check(text.find("called from D2R+0x406550") != std::string::npos, "the call chain names the game function that called the plugin");
	}
	Check(text.find("of the samples") != std::string::npos || text.find("of the time") == std::string::npos, "samples without times are counted as samples");

	// 3b. deep chains (the render-graph wait of 2026-11-26, 12 game frames): samples are still
	//     grouped by their first 8 frames, and the printed chain goes on to the deepest frames.
	if (game.timestamp == 0x6ab3782c) {
		std::vector<lag::Sample> deep;
		const uint64_t           frames[] = { 0x9e9d40, 0x9e9770, 0x9e9ec0, 0xf1bd50, 0xe37640, 0x650300, 0x654900, 0x658020, 0x93b40, 0x8b3c0, 0xb62c0, 0x7e460 };
		for (int k = 0; k < 6; ++k) {
			lag::Sample s;
			for (const uint64_t f : frames) {
				s.pc[s.depth++] = G + f + 5;
			}
			if (k == 5) {
				s.pc[s.depth - 1] = G + 0x77530 + 5; // one sample with a different outermost caller
			}
			deep.push_back(s);
		}
		const std::string deepText = lag::DescribeSamples(table, deep.data(), deep.size(), "  ", nullptr);
		printf("%s", deepText.c_str());
		Check(deepText.find("most common call chain (6 of 6 samples)") != std::string::npos || deepText.find("6 of 6 samples") != std::string::npos,
		      "deep chains that differ past frame 8 stay one group");
		Check(deepText.find("called from D2R+0x93b40") != std::string::npos && deepText.find("called from D2R+0xb62c0") != std::string::npos
		          && deepText.find("called from D2R+0x7e460") != std::string::npos,
		      "the printed chain goes past 8 frames, to the outermost caller (the most common one)");
		Check(deepText.find("next most common") == std::string::npos, "and is not split into a second chain");
	}

	// 4. a plugin writing a log line, where one look waited 490 ms for the disk, beside a quick
	//    look in the game: the time-weighted report blames the disk, named after the plugin.
	if (game.timestamp == 0x6ab3782c) {
		lag::Module& ntdll = *table.Find(S + 0x500);
		ntdll.exportsLoaded = true;
		ntdll.exports       = { { 0x500, "NtFlushBuffersFile" } };
		table.logWriters    = { G + 0x7cb830 }; // stands for the loader's log function
		std::vector<lag::Sample> timed;
		lag::Sample              flush;
		for (const uint64_t pc : { S + 0x500, G + 0x7cb830 + 4, P + 0x3310, G + 0x406550 + 30 }) {
			flush.pc[flush.depth++] = pc;
		}
		flush.weight  = 490;
		flush.stuckMs = 490;
		timed.push_back(flush);
		lag::Sample quick;
		for (const uint64_t pc : { G + 0x492cf0 + 12, G + 0x406550 + 30 }) {
			quick.pc[quick.depth++] = pc;
		}
		quick.weight = 2;
		timed.push_back(quick);
		timed.push_back(quick);
		lag::Blame        disk;
		const std::string diskText = lag::DescribeSamples(table, timed.data(), timed.size(), "  ", &disk);
		printf("%s  main cause: %s\n", diskText.c_str(), disk.disk.c_str());
		Check(disk.kindNote == "disk" && disk.label == "d2rl-example.dll writing a log line", "a log line written to disk is the main cause, named after the plugin");
		Check(disk.share > 0.98, "the waiting look counts for the time it waited (99%, not 1 of 3 samples)");
		Check(disk.disk.find("490 ms") != std::string::npos, "the wait for the disk is given");
		Check(diskText.find("waiting for the disk to store a file 99%") != std::string::npos, "doing: the disk wait is named");

		table.logWriters.clear(); // the same flush outside a log call: a file, not a log line
		lag::Blame file;
		lag::DescribeSamples(table, timed.data(), timed.size(), "  ", &file);
		Check(file.label == "d2rl-example.dll writing a file", "a flush outside a log call is a file being written");
	}

	printf("%s\n", g_failed == 0 ? "core test: ok" : "core test: FAILED");
	// the client's unit table, found from the game's own walker functions
	{
		std::vector<lag::UnitWalker> walkers;
		lag::FindUnitWalkers(image.data() + 0x1000, std::min<size_t>(image.size() - 0x1000, 0x1c00000), 0x1000, walkers);
		const lag::UnitTable units = lag::PickUnitTable(walkers);
		printf("  unit table: %zu walkers, table +0x%x, next +0x%x, %d agree\n", walkers.size(), units.rva, units.next, units.seen);
		Check(units.rva == 0x2A23910 && units.next == 0x158, "unit table found by its walker functions (+0x2a23910, next +0x158)");
		std::vector<lag::UnitWalker> few(walkers.begin(), walkers.begin() + std::min<size_t>(2, walkers.size()));
		Check(lag::PickUnitTable(few).rva == 0, "two walkers are not enough to trust");
		std::vector<uint8_t> noise(1 << 20);
		for (size_t i = 0; i < noise.size(); ++i) noise[i] = static_cast<uint8_t>(i * 2654435761u >> 13);
		std::vector<lag::UnitWalker> none;
		lag::FindUnitWalkers(noise.data(), noise.size(), 0x1000, none);
		Check(none.empty() && lag::PickUnitTable(none).rva == 0, "no table in other bytes");
	}
	return g_failed == 0 ? 0 : 1;
}
