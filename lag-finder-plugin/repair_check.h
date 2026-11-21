// "lag repair": why does Repair All do nothing?
//
// The server takes a Repair All only when the price the client sends equals the price the
// server works out itself (0x53ff16 in the 6ab3782c image: a different number = the request is
// dropped without a message). Both prices are added up from the client's and the server's own
// copy of every equipped item. This command reads both copies of every equipped item and lists
// where they disagree. It changes nothing.
//
//   1. UI thread:   the local player's equipped items (SDK handles), then each item's CLIENT
//                   copy, found by runtime id in the client unit table.
//   2. game thread: each item's SERVER copy through ItemService::editNativeItem (read only).
//   3. UI thread:   the comparison to the console; the full report to lag-finder\repair-check.txt.
//
// Included inside plugin.cpp's anonymous namespace (uses g_ctx, g_threads, SafeReadBytes, ...).

namespace repair {

// image 6ab3782c functions, the same ones the game's repair-all routine uses
constexpr uint64_t kGetStat      = 0x2f5020; // (unit, stat, layer) -> value
constexpr uint64_t kMaxDur       = 0x2f4b60; // (item) -> max durability with bonuses
constexpr uint64_t kMaxQty       = 0x3719e0; // (item) -> max quantity
constexpr uint64_t kHasDur       = 0x36ab40; // (item) -> item type has durability
constexpr uint64_t kDurOn        = 0x373540; // (item) -> durability not switched off (indestructible etc.)
constexpr uint64_t kHasQty       = 0x3807b0; // (item) -> uses quantity
constexpr uint64_t kItemData     = 0x34a500; // (item) -> item data (+0x18 flags)
constexpr int      kMaxStats     = 512;
// item flag bits that only one side keeps (seen 2026-11-21: client 0x1, server 0x80000 on every item)
constexpr uint32_t kSideFlags    = 0x00080001;
constexpr int      kMaxItems     = 16;
constexpr int      kMaxCharges   = 16;

using GetStatFn  = int(__fastcall*)(void* unit, int stat, uint16_t layer);
using ItemIntFn  = int(__fastcall*)(void* item);
using ItemPtrFn  = void*(__fastcall*)(void* item);

struct StatEntry {
	uint32_t stat;
	uint16_t layer;
	int32_t  value;
};

struct Copy {
	bool      found      = false;
	int       durability = 0, maxDurability = 0, quantity = 0, maxQuantity = 0;
	bool      hasDur = false, durOn = false, hasQty = false;
	int       chargeCount = 0;
	uint32_t  charges[kMaxCharges] = {}; // value word: low byte = charges left, >> 8 = max
	uint32_t  flags = 0;
	int       baseCount = 0, fullCount = 0;
	StatEntry base[kMaxStats];
	StatEntry full[kMaxStats];
};

struct Item {
	D2RL::ItemHandle handle = D2RL::InvalidItemHandle;
	uint32_t         runtimeId = 0, code = 0;
	int32_t          bodyLocation = -1;
	int              serverResult = -1;
	Copy             client, server;
};

struct Request {
	int  count = 0;
	Item items[kMaxItems];
};

const D2RL::InventoryService* g_inventory = nullptr;
const D2RL::ItemService*      g_items     = nullptr;
std::atomic<bool>             g_busy { false };
Request*                      g_request = nullptr; // owned by the job chain while g_busy

template <typename Fn> Fn At(uint64_t rva) {
	return reinterpret_cast<Fn>(g_exeBase + rva);
}

int ReadList(uintptr_t list, size_t pointerAt, StatEntry* out) {
	uint8_t head[0xC0] = {};
	if (list == 0 || !SafeReadBytes(list, head, sizeof(head))) {
		return -1;
	}
	uintptr_t entries = 0;
	uint32_t  count   = 0;
	memcpy(&entries, head + pointerAt, sizeof(entries));
	memcpy(&count, head + pointerAt + 8, sizeof(count));
	if (entries == 0 || count == 0) {
		return 0;
	}
	count = std::min<uint32_t>(count, kMaxStats);
	static uint8_t raw[kMaxStats * 16];
	if (!SafeReadBytes(entries, raw, count * 16)) {
		return -1;
	}
	for (uint32_t i = 0; i < count; ++i) {
		uint16_t layer;
		uint32_t stat;
		int32_t  value;
		memcpy(&layer, raw + i * 16, 2);
		memcpy(&stat, raw + i * 16 + 4, 4);
		memcpy(&value, raw + i * 16 + 8, 4);
		out[i] = { stat, layer, value };
	}
	return static_cast<int>(count);
}

// Reads one copy of an item. `unit` is a live item unit for the calling thread's side.
void ReadCopy(void* unit, Copy& copy) {
	uint32_t header[3] = {};
	if (unit == nullptr || !SafeReadBytes(reinterpret_cast<uintptr_t>(unit), header, sizeof(header)) || header[0] != 4) {
		return;
	}
	copy.found         = true;
	copy.hasDur        = At<ItemIntFn>(kHasDur)(unit) != 0;
	copy.durOn         = At<ItemIntFn>(kDurOn)(unit) != 0;
	copy.durability    = At<GetStatFn>(kGetStat)(unit, 72, 0);
	copy.maxDurability = At<ItemIntFn>(kMaxDur)(unit);
	copy.hasQty        = At<ItemIntFn>(kHasQty)(unit) != 0;
	copy.quantity      = At<GetStatFn>(kGetStat)(unit, 70, 0);
	copy.maxQuantity   = At<ItemIntFn>(kMaxQty)(unit);
	if (void* data = At<ItemPtrFn>(kItemData)(unit)) {
		SafeReadBytes(reinterpret_cast<uintptr_t>(data) + 0x18, &copy.flags, sizeof(copy.flags));
	}
	uintptr_t list = 0;
	SafeReadBytes(reinterpret_cast<uintptr_t>(unit) + 0x88, &list, sizeof(list));
	copy.baseCount = ReadList(list, 0x30, copy.base);
	copy.fullCount = ReadList(list, 0xA8, copy.full);
	// Charged skills = stat 204 entries (layer = skill, value = charges left + max * 256). Taken
	// from the 16-byte list: the game's 8-byte entry helper 0x2f84b0 gave stat ids, not values.
	for (int i = 0; i < copy.fullCount && copy.chargeCount < kMaxCharges; ++i) {
		if (copy.full[i].stat == 204) {
			copy.charges[copy.chargeCount++] = static_cast<uint32_t>(copy.full[i].value);
		}
	}
}

// What the game's repair-all routine counts as "needs repair" for this copy.
bool NeedsRepair(const Copy& c) {
	if (c.hasDur && c.durOn && c.maxDurability != 0 && c.durability != c.maxDurability) {
		return true;
	}
	if (c.hasQty && c.quantity < c.maxQuantity) {
		return true;
	}
	for (int i = 0; i < c.chargeCount; ++i) {
		if (static_cast<int>(c.charges[i] & 0xff) < static_cast<int>(c.charges[i] >> 8)) {
			return true;
		}
	}
	return false;
}

uintptr_t FindClientItem(uint32_t id) {
	uintptr_t buckets[128] = {};
	if (!SafeReadBytes(g_exeBase + kClientUnits + 4 * 0x400, buckets, sizeof(buckets))) {
		return 0;
	}
	int guard = 0;
	for (uintptr_t unit : buckets) {
		while (unit != 0 && guard++ < 16384) {
			uint32_t header[3] = {};
			if (!SafeReadBytes(unit, header, sizeof(header)) || header[0] != 4) {
				break;
			}
			if (header[2] == id) {
				return unit;
			}
			if (!SafeReadBytes(unit + 0x158, &unit, sizeof(unit))) {
				break;
			}
		}
	}
	return 0;
}

std::string Code(uint32_t code) {
	std::string text;
	for (int i = 0; i < 4; ++i) {
		const char c = static_cast<char>((code >> (8 * i)) & 0xff);
		if (c > ' ' && c < 127) {
			text += c;
		}
	}
	return text.empty() ? "?" : text;
}

const char* SlotName(int32_t location) {
	static const char* names[] = { "none", "head", "amulet", "body", "right hand", "left hand", "right ring", "left ring", "belt", "feet", "gloves", "right hand (swap)", "left hand (swap)" };
	return location >= 0 && location <= 12 ? names[location] : "other";
}

void AddCopy(std::string& out, const char* side, const Copy& c) {
	if (!c.found) {
		Add(out, "    %-6s not found\n", side);
		return;
	}
	Add(out, "    %-6s durability %d/%d%s, quantity %d/%d%s, flags 0x%08x, needs repair: %s\n", side, c.durability, c.maxDurability,
	    !c.hasDur ? " (no durability)" : !c.durOn ? " (durability off)" : "", c.quantity, c.maxQuantity, c.hasQty ? "" : " (no quantity)", c.flags,
	    NeedsRepair(c) ? "yes" : "no");
	if (c.chargeCount > 0) {
		Add(out, "           charges:");
		for (int i = 0; i < c.chargeCount; ++i) {
			Add(out, " %u/%u", c.charges[i] & 0xff, c.charges[i] >> 8);
		}
		Add(out, "\n");
	}
}

// Lists stat entries that differ between the two copies of one list. Returns how many.
int DiffList(std::string& out, const char* name, const StatEntry* a, int na, const StatEntry* b, int nb) {
	if (na < 0 || nb < 0) {
		Add(out, "    %s stats: could not be read (client %d, server %d)\n", name, na, nb);
		return 0;
	}
	std::map<std::pair<uint32_t, uint16_t>, std::pair<int64_t, int64_t>> values; // missing = INT64_MIN
	for (int i = 0; i < na; ++i) {
		values[{ a[i].stat, a[i].layer }] = { a[i].value, INT64_MIN };
	}
	for (int i = 0; i < nb; ++i) {
		auto it = values.find({ b[i].stat, b[i].layer });
		if (it == values.end()) {
			values[{ b[i].stat, b[i].layer }] = { INT64_MIN, b[i].value };
		} else {
			it->second.second = b[i].value;
		}
	}
	int differ = 0;
	for (const auto& [key, pair] : values) {
		if (pair.first == pair.second) {
			continue;
		}
		++differ;
		const auto show = [](int64_t v) { return v == INT64_MIN ? std::string("missing") : std::to_string(v); };
		Add(out, "    %s stat %u (layer %u): client %s, server %s\n", name, key.first, key.second, show(pair.first).c_str(), show(pair.second).c_str());
	}
	return differ;
}

bool SameCopy(const Copy& a, const Copy& b) {
	if (a.durability != b.durability || a.maxDurability != b.maxDurability || a.quantity != b.quantity || a.maxQuantity != b.maxQuantity || a.hasDur != b.hasDur
	    || a.durOn != b.durOn || a.hasQty != b.hasQty || a.chargeCount != b.chargeCount || (a.flags & ~kSideFlags) != (b.flags & ~kSideFlags)) {
		return false;
	}
	for (int i = 0; i < a.chargeCount; ++i) {
		if (a.charges[i] != b.charges[i]) {
			return false;
		}
	}
	return true;
}

void __cdecl PrintJob(const D2RL::PluginContext*, void*) noexcept {
	Request* request = g_request;
	std::string report, console;
	Add(report, "Lag Finder %s - repair check, %s\n", kVersion, Stamp(Now(), true).c_str());
	Add(report, "Both copies of every equipped item (client = what your game shows and prices, server = what the game checks the price against).\n");
	Add(report, "Repair All is dropped when the two prices differ, so any difference below in durability, quantity, charges or stats can be the cause.\n\n");
	int differing = 0, needClient = 0, needServer = 0, unread = 0;
	std::string names;
	for (int i = 0; i < request->count; ++i) {
		Item& item = request->items[i];
		std::string why;
		if (item.serverResult != 0) {
			why = " - server copy not read: " + std::string(item.serverResult == 1000 ? "not among the server's equipped items"
			                                           : item.serverResult >= 2000      ? "no server player, result " + std::to_string(item.serverResult - 2000)
			                                           : item.serverResult == 9         ? "stale handle (result 9)"
			                                                                            : "result " + std::to_string(item.serverResult));
		}
		Add(report, "%s: %s (id %u)%s\n", SlotName(item.bodyLocation), Code(item.code).c_str(), item.runtimeId, why.c_str());
		AddCopy(report, "client", item.client);
		AddCopy(report, "server", item.server);
		needClient += item.client.found && NeedsRepair(item.client);
		needServer += item.server.found && NeedsRepair(item.server);
		int diffs = 0;
		if (!item.client.found || !item.server.found) {
			++unread;
			Add(report, "    -> not compared (%s copy missing)\n\n", !item.client.found ? "client" : "server");
			continue;
		}
		diffs += SameCopy(item.client, item.server) ? 0 : 1;
		diffs += DiffList(report, "own", item.client.base, item.client.baseCount, item.server.base, item.server.baseCount);
		diffs += DiffList(report, "total", item.client.full, item.client.fullCount, item.server.full, item.server.fullCount);
		if (diffs > 0) {
			++differing;
			Add(report, "    -> THE TWO COPIES DIFFER\n");
			Add(names, "%s%s (%s)", names.empty() ? "" : ", ", Code(item.code).c_str(), SlotName(item.bodyLocation));
		}
		Add(report, "\n");
	}
	Add(console, "Lag Finder repair check: %d equipped items, %d need repair (client) / %d (server). ", request->count, needClient, needServer);
	if (differing == 0) {
		Add(console, unread == 0 ? "Client and server copies agree." : "The copies that could be read agree.");
	} else {
		Add(console, "%d differ: %s.", differing, names.c_str());
	}
	if (unread > 0) {
		Add(console, " %d could not be compared.", unread);
	}
	Add(console, " Details: lag-finder\\repair-check.txt");
	Add(report, "%s\n", console.c_str());
	SaveText(g_outDir + L"\\repair-check.txt", report, false);
	LogF("%s", console.c_str());
	g_ctx->WriteConsoleMessage(console.c_str());
	delete request;
	g_request = nullptr;
	g_busy.store(false);
}

void __cdecl ReadServerItem(const D2RL::PluginContext*, void* nativeItem, void* userData) noexcept {
	ReadCopy(nativeItem, static_cast<Item*>(userData)->server);
}

struct ServerList {
	int              count = 0;
	uint32_t         ids[kMaxItems] = {};
	D2RL::ItemHandle handles[kMaxItems] = {};
};

D2RL::Inventory::IterationAction __cdecl CollectServerItem(const D2RL::PluginContext*, const D2RL::Items::ItemInfo* info, void* userData) noexcept {
	ServerList* list = static_cast<ServerList*>(userData);
	if (info != nullptr && info->structSize >= D2RL::Items::ItemInfoRequiredSize && list->count < kMaxItems) {
		list->ids[list->count]       = info->runtimeId;
		list->handles[list->count++] = info->handle;
	}
	return D2RL::Inventory::IterationAction::Continue;
}

void __cdecl ServerJob(const D2RL::PluginContext* context, void*) noexcept {
	Request* request = g_request;
	// Handles taken on the UI thread are refused here (StaleHandle, seen in game 2026-11-21), so
	// the equipped items are listed again on this thread, as the SDK's game-rules sample does.
	ServerList         list;
	D2RL::PlayerHandle player = D2RL::InvalidPlayerHandle;
	const int          playerResult = static_cast<int>(g_inventory->getLocalPlayer(context, &player));
	if (playerResult == 0) {
		const D2RL::Inventory::ItemFilter filter {
			.structSize    = D2RL::Inventory::ItemFilterSize,
			.flags         = 0,
			.containerMask = D2RL::Items::ContainerBit(D2RL::Items::ItemContainer::Equipment),
			.reserved      = 0,
		};
		static_cast<void>(g_inventory->forEachInventoryItem(context, player, &filter, CollectServerItem, &list));
	}
	for (int i = 0; i < request->count; ++i) {
		Item& item        = request->items[i];
		item.serverResult = playerResult == 0 ? 1000 : 2000 + playerResult; // 1000 = not equipped on the server side, 2000+n = no player (result n)
		for (int j = 0; j < list.count; ++j) {
			if (list.ids[j] == item.runtimeId) {
				item.serverResult = static_cast<int>(g_items->editNativeItem(context, list.handles[j], ReadServerItem, &item));
				break;
			}
		}
	}
	if (g_threads->runOnUiThread(g_ctx, PrintJob, nullptr) != D2RL::Threads::Result::Success) {
		LogF("repair check: could not get back to the UI thread");
		delete request;
		g_request = nullptr;
		g_busy.store(false);
	}
}

D2RL::Inventory::IterationAction __cdecl CollectItem(const D2RL::PluginContext*, const D2RL::Items::ItemInfo* info, void* userData) noexcept {
	Request* request = static_cast<Request*>(userData);
	if (info != nullptr && info->structSize >= D2RL::Items::ItemInfoRequiredSize && request->count < kMaxItems) {
		Item& item        = request->items[request->count++];
		item.handle       = info->handle;
		item.runtimeId    = info->runtimeId;
		item.code         = info->code;
		item.bodyLocation = info->bodyLocation;
	}
	return D2RL::Inventory::IterationAction::Continue;
}

void Fail(const char* text) {
	g_ctx->WriteConsoleMessage(text);
	LogF("%s", text);
	delete g_request;
	g_request = nullptr;
	g_busy.store(false);
}

void __cdecl ClientJob(const D2RL::PluginContext* context, void*) noexcept {
	D2RL::PlayerHandle player = D2RL::InvalidPlayerHandle;
	if (g_inventory->getLocalPlayer(context, &player) != D2RL::Inventory::Result::Success) {
		Fail("Lag Finder repair check: no local player (are you in a game?)");
		return;
	}
	Request*                          request = g_request;
	const D2RL::Inventory::ItemFilter filter {
		.structSize    = D2RL::Inventory::ItemFilterSize,
		.flags         = 0,
		.containerMask = D2RL::Items::ContainerBit(D2RL::Items::ItemContainer::Equipment),
		.reserved      = 0,
	};
	static_cast<void>(g_inventory->forEachInventoryItem(context, player, &filter, CollectItem, request));
	if (request->count == 0) {
		Fail("Lag Finder repair check: no equipped items found");
		return;
	}
	for (int i = 0; i < request->count; ++i) {
		ReadCopy(reinterpret_cast<void*>(FindClientItem(request->items[i].runtimeId)), request->items[i].client);
	}
	if (g_threads->runOnGameThread(g_ctx, ServerJob, nullptr) != D2RL::Threads::Result::Success) {
		Fail("Lag Finder repair check: the game thread did not take the job");
	}
}

// From the console command. Returns the text to show at once.
const char* Start() {
	if (g_threads == nullptr) {
		return "Lag Finder repair check: no thread service";
	}
	// the image's own header stamp (g_modules belongs to the watcher thread)
	uint32_t ntAt = 0, stamp = 0;
	if (!SafeReadBytes(g_exeBase + 0x3c, &ntAt, sizeof(ntAt)) || !SafeReadBytes(g_exeBase + ntAt + 8, &stamp, sizeof(stamp)) || stamp != kKnownImage) {
		return "Lag Finder repair check: only works on the game image it was written for (6ab3782c)";
	}
	if (g_inventory == nullptr && (g_ctx->QueryService(&g_inventory) != D2RL::ServiceQueryResult::Success
	                                  || !D2RL::HasInventoryServiceField(g_inventory, offsetof(D2RL::InventoryService, getLocalPlayer) + sizeof(void*)))) {
		g_inventory = nullptr;
		return "Lag Finder repair check: this D2RLoader has no inventory service";
	}
	if (g_items == nullptr && (g_ctx->QueryService(&g_items) != D2RL::ServiceQueryResult::Success
	                              || !D2RL::HasItemServiceField(g_items, offsetof(D2RL::ItemService, editNativeItem) + sizeof(void*)))) {
		g_items = nullptr;
		return "Lag Finder repair check: this D2RLoader has no item service";
	}
	if (g_busy.exchange(true)) {
		return "Lag Finder repair check: still running";
	}
	g_request = new Request();
	if (g_threads->runOnUiThread(g_ctx, ClientJob, nullptr) != D2RL::Threads::Result::Success) {
		delete g_request;
		g_request = nullptr;
		g_busy.store(false);
		return "Lag Finder repair check: the UI thread did not take the job";
	}
	return "Lag Finder repair check: reading both copies of your equipped items...";
}

// ---- repair trace -------------------------------------------------------------------------
//
// About 12 times a second: durability, quantity and charges of every equipped item, on the
// client copy (UI thread) and the server copy (game thread). Each side keeps its last changes
// with a time stamp and what the character was doing. When the two copies disagree for more
// than 2 s, the histories go to lag-finder\repair-trace.log - the moment a server change never
// reached the client, and what was going on then. A second entry says when they agree again.
// Reads only, like "lag repair".
namespace trace {

constexpr int    kItems      = 16;
constexpr int    kHistory    = 24;
constexpr double kEveryMs    = 80.0;
constexpr double kMismatchMs = 2000.0;

struct Values {
	int      durability = 0, maxDurability = 0, quantity = 0;
	int      chargeCount = 0;
	uint32_t charges[4] = {};
	bool     operator==(const Values& o) const {
        if (durability != o.durability || maxDurability != o.maxDurability || quantity != o.quantity || chargeCount != o.chargeCount) {
            return false;
        }
        for (int i = 0; i < chargeCount; ++i) {
            if (charges[i] != o.charges[i]) {
                return false;
            }
        }
        return true;
	}
};

struct Change {
	int64_t  at = 0;
	Values   before, after;
	uint32_t playerMode = 0xffffffffu;
};

struct Side {
	bool   seen = false;
	Values now;
	Change history[kHistory];
	int    next = 0, count = 0;
};

struct Tracked {
	uint32_t id = 0, code = 0;
	int32_t  slot = -1;
	bool     used = false, equippedClient = false, equippedServer = false;
	Side     client, server;
	int64_t  differSince = 0;
	bool     reported    = false;
};

// Its own lock: never g_lock, which the watcher thread uses around threads it pauses.
struct TraceLock {
	CRITICAL_SECTION section;
	TraceLock() { InitializeCriticalSection(&section); }
};
TraceLock g_traceLock;
struct TraceLocked {
	TraceLocked() { EnterCriticalSection(&g_traceLock.section); }
	~TraceLocked() { LeaveCriticalSection(&g_traceLock.section); }
};

Tracked           g_tracked[kItems]; // under g_traceLock
std::atomic<bool> g_on { false };
std::atomic<bool> g_queued { false };
int64_t           g_nextAt  = 0; // frame thread only
int               g_reports = 0; // under g_traceLock
std::wstring      g_file;

// What the client's copy of the player is doing (unit mode). Single player: the client table
// holds one player.
uint32_t ClientPlayerMode() {
	uintptr_t buckets[128] = {};
	if (!SafeReadBytes(g_exeBase + kClientUnits, buckets, sizeof(buckets))) {
		return 0xffffffffu;
	}
	for (uintptr_t unit : buckets) {
		uint32_t header[4] = {};
		if (unit != 0 && SafeReadBytes(unit, header, sizeof(header)) && header[0] == 0) {
			return header[3];
		}
	}
	return 0xffffffffu;
}

const char* ModeName(uint32_t mode) {
	static const char* names[] = { "dead", "standing", "walking", "running", "getting hit", "standing in town", "walking in town", "attacking (1)", "attacking (2)", "blocking",
		                           "casting", "throwing", "kicking", "skill 1", "skill 2", "skill 3", "skill 4", "dead", "sequence", "knocked back" };
	return mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "?";
}

void LightRead(void* unit, Values& v) {
	v               = Values {};
	v.durability    = At<GetStatFn>(kGetStat)(unit, 72, 0);
	v.maxDurability = At<ItemIntFn>(kMaxDur)(unit);
	v.quantity      = At<GetStatFn>(kGetStat)(unit, 70, 0);
	uintptr_t list  = 0;
	SafeReadBytes(reinterpret_cast<uintptr_t>(unit) + 0x88, &list, sizeof(list));
	uint8_t head[0xC0] = {};
	if (list == 0 || !SafeReadBytes(list, head, sizeof(head))) {
		return;
	}
	uintptr_t entries = 0;
	uint32_t  count   = 0;
	memcpy(&entries, head + 0xA8, 8);
	memcpy(&count, head + 0xB0, 4);
	count = std::min<uint32_t>(count, 256);
	static thread_local uint8_t raw[256 * 16];
	if (entries == 0 || count == 0 || !SafeReadBytes(entries, raw, count * 16)) {
		return;
	}
	for (uint32_t i = 0; i < count && v.chargeCount < 4; ++i) {
		uint32_t stat;
		int32_t  value;
		memcpy(&stat, raw + i * 16 + 4, 4);
		memcpy(&value, raw + i * 16 + 8, 4);
		if (stat == 204) {
			v.charges[v.chargeCount++] = static_cast<uint32_t>(value);
		}
	}
}

Tracked* Find(uint32_t id, bool create) {
	for (Tracked& t : g_tracked) {
		if (t.used && t.id == id) {
			return &t;
		}
	}
	if (!create) {
		return nullptr;
	}
	for (Tracked& t : g_tracked) {
		if (!t.used) {
			t      = Tracked {};
			t.used = true;
			t.id   = id;
			return &t;
		}
	}
	return nullptr;
}

void Record(Side& side, const Values& v, int64_t now, uint32_t mode) {
	if (side.seen && !(side.now == v)) {
		Change& c    = side.history[side.next];
		c.at         = now;
		c.before     = side.now;
		c.after      = v;
		c.playerMode = mode;
		side.next    = (side.next + 1) % kHistory;
		side.count   = std::min(side.count + 1, kHistory);
	}
	side.now  = v;
	side.seen = true;
}

std::string Show(const Values& v) {
	std::string text;
	Add(text, "durability %d/%d", v.durability, v.maxDurability);
	if (v.quantity != 0) {
		Add(text, ", quantity %d", v.quantity);
	}
	for (int i = 0; i < v.chargeCount; ++i) {
		Add(text, ", charges %u/%u", v.charges[i] & 0xff, v.charges[i] >> 8);
	}
	return text;
}

void AddHistory(std::string& out, const char* name, const Side& side) {
	Add(out, "  %s now: %s\n", name, Show(side.now).c_str());
	if (side.count == 0) {
		Add(out, "  %s changes: none seen since tracking began\n", name);
		return;
	}
	Add(out, "  %s changes (oldest first):\n", name);
	for (int k = 0; k < side.count; ++k) {
		const Change& c = side.history[(side.next - side.count + k + kHistory) % kHistory];
		Add(out, "    %s  %s  ->  %s   (character %s)\n", Stamp(c.at, false).c_str(), Show(c.before).c_str(), Show(c.after).c_str(), ModeName(c.playerMode));
	}
}

void AddWears(std::string& out, uint32_t id);  // below, with the hook
void AddEvents(std::string& out, uint32_t id); // below, with the wide net
void DrainEvents();

// Under g_traceLock, after a server read.
void Compare(int64_t now) {
	for (Tracked& t : g_tracked) {
		if (!t.used || !t.client.seen || !t.server.seen || !t.equippedClient || !t.equippedServer) {
			continue;
		}
		const bool differ = !(t.client.now == t.server.now);
		if (differ && t.differSince == 0) {
			t.differSince = now;
		}
		if (differ && !t.reported && Ms(now - t.differSince) >= kMismatchMs && g_reports < 200) {
			t.reported = true;
			++g_reports;
			std::string out;
			Add(out, "==== %s  %s (%s, id %u): the two copies have disagreed for %.1f s ====\n", Stamp(now, true).c_str(), Code(t.code).c_str(), SlotName(t.slot), t.id,
			    Ms(now - t.differSince) / 1000.0);
			bool loading = false;
			Add(out, "  where: %s\n", WhereLine(t.differSince, &loading).c_str());
			AddHistory(out, "server", t.server);
			AddHistory(out, "client", t.client);
			AddWears(out, t.id);
			AddEvents(out, t.id);
			Add(out, "\n");
			SaveText(g_file, out, true);
			LogF("repair trace: %s (%s) - server %s, client %s; written to repair-trace.log", Code(t.code).c_str(), SlotName(t.slot), Show(t.server.now).c_str(),
			     Show(t.client.now).c_str());
		}
		if (!differ && t.differSince != 0) {
			if (t.reported) {
				std::string out;
				Add(out, "---- %s  %s (%s, id %u): the copies agree again after %.1f s (%s)\n\n", Stamp(now, true).c_str(), Code(t.code).c_str(), SlotName(t.slot), t.id,
				    Ms(now - t.differSince) / 1000.0, Show(t.server.now).c_str());
				SaveText(g_file, out, true);
			}
			t.differSince = 0;
			t.reported    = false;
		}
	}
}

struct Seen {
	int              count = 0;
	uint32_t         ids[kItems]     = {};
	uint32_t         codes[kItems]   = {};
	int32_t          slots[kItems]   = {};
	D2RL::ItemHandle handles[kItems] = {};
};

D2RL::Inventory::IterationAction __cdecl Collect(const D2RL::PluginContext*, const D2RL::Items::ItemInfo* info, void* userData) noexcept {
	Seen* seen = static_cast<Seen*>(userData);
	if (info != nullptr && info->structSize >= D2RL::Items::ItemInfoRequiredSize && seen->count < kItems) {
		seen->ids[seen->count]       = info->runtimeId;
		seen->codes[seen->count]     = info->code;
		seen->slots[seen->count]     = info->bodyLocation;
		seen->handles[seen->count++] = info->handle;
	}
	return D2RL::Inventory::IterationAction::Continue;
}

bool ListEquipped(const D2RL::PluginContext* context, Seen& seen) {
	D2RL::PlayerHandle player = D2RL::InvalidPlayerHandle;
	if (g_inventory->getLocalPlayer(context, &player) != D2RL::Inventory::Result::Success) {
		return false;
	}
	const D2RL::Inventory::ItemFilter filter {
		.structSize    = D2RL::Inventory::ItemFilterSize,
		.flags         = 0,
		.containerMask = D2RL::Items::ContainerBit(D2RL::Items::ItemContainer::Equipment),
		.reserved      = 0,
	};
	return g_inventory->forEachInventoryItem(context, player, &filter, Collect, &seen) == D2RL::Inventory::Result::Success;
}

struct ServerRead {
	Values values;
	bool   ok = false;
};

void __cdecl ReadServer(const D2RL::PluginContext*, void* nativeItem, void* userData) noexcept {
	uint32_t type = 0;
	if (nativeItem != nullptr && SafeReadBytes(reinterpret_cast<uintptr_t>(nativeItem), &type, sizeof(type)) && type == 4) {
		LightRead(nativeItem, static_cast<ServerRead*>(userData)->values);
		static_cast<ServerRead*>(userData)->ok = true;
	}
}

void __cdecl ServerStep(const D2RL::PluginContext* context, void* modeData) noexcept {
	const uint32_t mode = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(modeData));
	Seen           seen;
	ServerRead     reads[kItems];
	if (ListEquipped(context, seen)) {
		for (int i = 0; i < seen.count; ++i) {
			static_cast<void>(g_items->editNativeItem(context, seen.handles[i], ReadServer, &reads[i]));
		}
	}
	const int64_t now = Now();
	{
		const TraceLocked lock;
		for (Tracked& t : g_tracked) {
			t.equippedServer = false;
		}
		for (int i = 0; i < seen.count; ++i) {
			if (!reads[i].ok) {
				continue;
			}
			if (Tracked* t = Find(seen.ids[i], true)) {
				t->equippedServer = true;
				Record(t->server, reads[i].values, now, mode);
			}
		}
		Compare(now);
	}
	g_queued.store(false);
}

void __cdecl ClientStep(const D2RL::PluginContext* context, void*) noexcept {
	Seen           seen;
	const bool     listed = ListEquipped(context, seen);
	const uint32_t mode   = ClientPlayerMode();
	Values         values[kItems];
	bool           found[kItems] = {};
	for (int i = 0; listed && i < seen.count; ++i) {
		if (void* unit = reinterpret_cast<void*>(FindClientItem(seen.ids[i]))) {
			LightRead(unit, values[i]);
			found[i] = true;
		}
	}
	const int64_t now = Now();
	{
		const TraceLocked lock;
		for (Tracked& t : g_tracked) {
			t.equippedClient = false;
		}
		for (int i = 0; listed && i < seen.count; ++i) {
			Tracked* t = found[i] ? Find(seen.ids[i], true) : nullptr;
			if (t == nullptr) {
				continue;
			}
			t->code           = seen.codes[i];
			t->slot           = seen.slots[i];
			t->equippedClient = true;
			Record(t->client, values[i], now, mode);
		}
		// forget items that are no longer equipped on either side
		for (Tracked& t : g_tracked) {
			if (t.used && !t.equippedClient && !t.equippedServer) {
				t.used = false;
			}
		}
	}
	if (g_threads->runOnGameThread(g_ctx, ServerStep, reinterpret_cast<void*>(static_cast<uintptr_t>(mode))) != D2RL::Threads::Result::Success) {
		g_queued.store(false);
	}
}

// Frame thread, every frame.
void FrameStep(int64_t now) {
	if (!g_on.load(std::memory_order_relaxed) || !g_inGame.load(std::memory_order_relaxed) || now < g_nextAt) {
		return;
	}
	g_nextAt = now + Ticks(kEveryMs);
	DrainEvents();
	if (g_queued.exchange(true)) {
		return;
	}
	if (g_threads->runOnUiThread(g_ctx, ClientStep, nullptr) != D2RL::Threads::Result::Success) {
		g_queued.store(false);
	}
}

// ---- the weapon wear routine, watched ----
// 0x441b10(game, player, item): a weapon's chance to lose durability on use. Every path in it
// that lowers durability then sends the new value to the player's client (0x47a190 after
// 0x48fde0(player) gives the client; the send is skipped only when that is null). So a drop
// seen here with a client = the update was handed to D2RLoader's send; a server drop with no
// call here = something else lowered it without telling the client.
constexpr uint64_t kWearRva        = 0x441b10;
constexpr uint8_t  kWearEntry[]    = { 0x48, 0x89, 0x6c, 0x24, 0x10, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57 };
constexpr uint64_t kPlayerClient   = 0x48fde0;
constexpr int      kWearHistory    = 48;
using WearFn                       = uint64_t(__fastcall*)(void* game, void* player, void* item);
using PlayerClientFn               = void*(__fastcall*)(void* player);
WearFn g_originalWear              = nullptr;

struct Wear {
	int64_t  at = 0;
	uint32_t itemId = 0;
	int      before = 0, after = 0;
	bool     client = false;
};
Wear g_wears[kWearHistory]; // under g_traceLock
int  g_wearNext = 0, g_wearCount = 0;
std::atomic<uint32_t> g_wearCalls { 0 };

uint64_t __fastcall WearHook(void* game, void* player, void* item) {
	uint32_t header[3] = {};
	const bool isItem = item != nullptr && SafeReadBytes(reinterpret_cast<uintptr_t>(item), header, sizeof(header)) && header[0] == 4;
	const int  before = isItem ? At<GetStatFn>(kGetStat)(item, 72, 0) : 0;
	const uint64_t result = g_originalWear(game, player, item);
	g_wearCalls.fetch_add(1, std::memory_order_relaxed);
	if (isItem) {
		const int after = At<GetStatFn>(kGetStat)(item, 72, 0);
		if (after != before) {
			const bool      client = player != nullptr && reinterpret_cast<PlayerClientFn>(g_exeBase + kPlayerClient)(player) != nullptr;
			const TraceLocked lock;
			g_wears[g_wearNext] = { Now(), header[2], before, after, client };
			g_wearNext          = (g_wearNext + 1) % kWearHistory;
			g_wearCount         = std::min(g_wearCount + 1, kWearHistory);
		}
	}
	return result;
}

// Under g_traceLock: the watched routine's durability drops for one item.
void AddWears(std::string& out, uint32_t id) {
	if (g_originalWear == nullptr) {
		Add(out, "  weapon wear routine: not watched (hook not installed)\n");
		return;
	}
	int shown = 0;
	for (int k = 0; k < g_wearCount; ++k) {
		const Wear& w = g_wears[(g_wearNext - g_wearCount + k + kWearHistory) % kWearHistory];
		if (w.itemId != id) {
			continue;
		}
		if (shown++ == 0) {
			Add(out, "  weapon wear routine (0x441b10) lowered it:\n");
		}
		Add(out, "    %s  durability %d -> %d, update %s\n", Stamp(w.at, false).c_str(), w.before, w.after,
		    w.client ? "handed to the send (player has a client)" : "NOT sent (player had no client)");
	}
	if (shown == 0) {
		Add(out, "  weapon wear routine (0x441b10): lowered nothing on this item (%u calls in all) - its durability was changed elsewhere\n", g_wearCalls.load());
	}
}

void InstallWearHook() {
	const D2RL::PluginApi* api = g_ctx->GetApi();
	if (api == nullptr || D2RL::ApiInstallInlineHook(api) == nullptr) {
		LogF("repair trace: no inline hooks in this loader; the weapon wear routine is not watched");
		return;
	}
	D2RL::InlineHookRegistration hook = D2RL::MakeInlineHook(kWearRva, kWearEntry, sizeof(kWearEntry), reinterpret_cast<void*>(&WearHook),
	                                                         reinterpret_cast<void**>(&g_originalWear));
	if (!D2RL::ApiInstallInlineHook(api)(g_ctx, &hook) || g_originalWear == nullptr) {
		g_originalWear = nullptr;
		LogF("repair trace: the weapon wear routine (0x441b10) could not be watched (not the expected code, or hooked by another plugin)");
		return;
	}
	LogF("repair trace: watching the weapon wear routine (0x441b10)");
}

// ---- the wide net: D2RLoader's own stat functions, watched ----
//
// D2RLoader replaced the game's stat functions with stubs `jmp [slot]` into D2RCore.dll. Each
// slot below is pointed at a small stub of ours that records the call and jumps on to D2RCore
// with every register as it was, so it works whatever the function's arguments are. The
// filter is cheap (a stat id of 70 or 72 first, then "is this an equipped item"), so the many
// other stat changes pass straight through. Events go to lag-finder\repair-events.log.
struct Watch {
	uint64_t    slot;  // RVA of the pointer slot in the game image
	const char* name;  // D2RCore's export name
	int         kind;  // how to read the arguments
};
enum Kind { kSetUnit, kSetList, kAnyArgs, kSend, kAssignSend, kReceive };
constexpr Watch kWatches[] = {
	{ 0x3e2a248, "SetWideUnitStat", kSetUnit },                  // stub 0x2f7d10 (unit, stat, value, layer)
	{ 0x3e2a250, "AddWideUnitStat", kSetUnit },                  // stub 0x2f34f0 (unit, stat, delta, layer)
	{ 0x3e2a230, "SetWideListStat", kSetList },                  // stubs 0x2f3030 / 0x2f7c00 (list, stat, value, layer)
	{ 0x3e2a238, "SetWideListStatFromSource", kAnyArgs },        // stub 0x2f7c20
	{ 0x3e2a1b8, "SendWideItemStatUpdate", kSend },              // stub 0x47a190 (client, item, flag, stat, value, layer)
	{ 0x3e2a1c0, "AssignAndSendWideItemStatUpdate", kAssignSend }, // stub 0x43eb30 (item, client, flag, stat, value, ...)
	{ 0x3e2a1d0, "ReceiveWideItemStatPacket", kReceive },        // stub 0x12c8d0 (client side)
	{ 0x3e2a3f0, "OnWideServerStatChanged", kAnyArgs },          // stub 0x46fdd0
	{ 0x3e2a3e0, "OnWideClientStatChanged", kAnyArgs },          // stub 0xfd1c0
};
constexpr int kWatchCount = static_cast<int>(sizeof(kWatches) / sizeof(kWatches[0]));

struct Event {
	int64_t  at = 0;
	uint32_t tid = 0;
	int      watch = 0;
	uint32_t itemId = 0, itemMode = 0;
	int      stat = 0, value = 0, before = 0;
	uint64_t extra = 0;  // layer, or "has a client" for sends
	uint32_t layer32 = 0; // sends: the layer argument as all 32 bits (the game writes only 16 at 0x441c4b)
	uint64_t caller = 0; // return address
	uint8_t  raw[32] = {}; // receive: the first bytes the second argument points at
	bool     hasRaw = false;
};
constexpr int     kEvents   = 4096;
Event             g_events[kEvents]; // under g_traceLock
uint32_t          g_eventNext = 0, g_eventDrained = 0;
std::atomic<int>  g_eventLines { 0 };
std::wstring      g_eventFile;
std::atomic<bool> g_netOn { false };
thread_local bool g_inLog = false;

uint64_t LfOrig[16] asm("lf_orig") __attribute__((used)) = {};

// unit -> true when it is an item in mode 1 (equipped, player or mercenary)
bool EquippedItem(uint64_t unit, uint32_t* id, uint32_t* mode) {
	if (unit < 0x10000 || (unit & 7) != 0) {
		return false;
	}
	uint32_t header[4] = {};
	if (!SafeReadBytes(unit, header, sizeof(header)) || header[0] != 4) {
		return false;
	}
	*id   = header[2];
	*mode = header[3];
	return header[3] == 1;
}

bool StatOfInterest(uint64_t value) {
	const uint32_t low = static_cast<uint32_t>(value);
	return low == 72 || low == 70;
}

// frame: [0] r9, [1] r8, [2] rdx, [3] rcx, [4] return address, [9] 5th argument, [10] 6th.
void LfLogImpl(int index, const uint64_t* frame) {
	if (index < 0 || index >= kWatchCount || !g_netOn.load(std::memory_order_relaxed)) {
		return;
	}
	const uint64_t rcx = frame[3], rdx = frame[2], r8 = frame[1], r9 = frame[0];
	const int      kind = kWatches[index].kind;
	// cheap first test: no 70/72 among the arguments = not ours
	if (kind == kSetUnit || kind == kSetList) {
		if (!StatOfInterest(rdx)) {
			return;
		}
	} else if (kind == kSend || kind == kAssignSend) {
		if (!StatOfInterest(r9) && static_cast<uint32_t>(r9) != 204) { // sends: charges too
			return;
		}
	} else if (kind == kAnyArgs) {
		if (!StatOfInterest(rdx) && !StatOfInterest(r8) && !StatOfInterest(r9)) {
			return;
		}
	}
	if (g_inLog) {
		return; // a stat call made by this logger itself
	}
	g_inLog = true;
	Event e;
	e.watch  = index;
	e.caller = frame[4];
	bool keep = false;
	if (kind == kSetUnit && EquippedItem(rcx, &e.itemId, &e.itemMode)) {
		e.stat   = static_cast<int>(static_cast<uint32_t>(rdx));
		e.value  = static_cast<int>(static_cast<uint32_t>(r8));
		e.extra  = r9 & 0xffff;
		e.before = At<GetStatFn>(kGetStat)(reinterpret_cast<void*>(rcx), e.stat, 0);
		keep     = true;
	} else if (kind == kSetList) {
		uint64_t owner = 0;
		if (rcx > 0x10000 && SafeReadBytes(rcx + 0xa0, &owner, sizeof(owner)) && EquippedItem(owner, &e.itemId, &e.itemMode)) {
			e.stat   = static_cast<int>(static_cast<uint32_t>(rdx));
			e.value  = static_cast<int>(static_cast<uint32_t>(r8));
			e.extra  = r9 & 0xffff;
			e.before = At<GetStatFn>(kGetStat)(reinterpret_cast<void*>(owner), e.stat, 0);
			keep     = true;
		}
	} else if (kind == kSend && EquippedItem(rdx, &e.itemId, &e.itemMode)) {
		e.stat  = static_cast<int>(static_cast<uint32_t>(r9));
		e.value = static_cast<int>(static_cast<uint32_t>(frame[9]));
		e.extra   = (rcx != 0 ? 1ull << 32 : 0) | (frame[10] & 0xffff);
		e.layer32 = static_cast<uint32_t>(frame[10]);
		keep    = true;
	} else if (kind == kAssignSend && EquippedItem(rcx, &e.itemId, &e.itemMode)) {
		e.stat  = static_cast<int>(static_cast<uint32_t>(r9));
		e.value = static_cast<int>(static_cast<uint32_t>(frame[9]));
		e.extra = rdx != 0 ? 1ull << 32 : 0;
		keep    = true;
	} else if (kind == kAnyArgs) {
		const uint64_t args[4] = { rcx, rdx, r8, r9 };
		for (int a = 0; a < 4 && !keep; ++a) {
			if (!EquippedItem(args[a], &e.itemId, &e.itemMode)) {
				continue;
			}
			for (int b = a + 1; b < 4; ++b) {
				if (StatOfInterest(args[b])) {
					e.stat  = static_cast<int>(static_cast<uint32_t>(args[b]));
					e.value = b + 1 < 4 ? static_cast<int>(static_cast<uint32_t>(args[b + 1])) : static_cast<int>(static_cast<uint32_t>(frame[9]));
					keep    = true;
					break;
				}
			}
		}
	} else if (kind == kReceive) {
		// every item stat packet the client gets; the layout is D2RLoader's, so it is kept raw
		e.extra  = rcx;
		e.hasRaw = rdx > 0x10000 && SafeReadBytes(rdx, e.raw, sizeof(e.raw));
		keep     = true;
	}
	if (keep) {
		e.at  = Now();
		e.tid = GetCurrentThreadId();
		const TraceLocked lock;
		g_events[g_eventNext % kEvents] = e;
		++g_eventNext;
	}
	g_inLog = false;
}

extern "C" void LfLog(int index, const uint64_t* frame) asm("lf_log") __attribute__((used));
void LfLog(int index, const uint64_t* frame) {
	LfLogImpl(index, frame);
}

#define LF_STUB(N)                                                                                         \
	".globl lf_stub" #N "\n"                                                                               \
	"lf_stub" #N ":\n"                                                                                     \
	"  push rcx\n  push rdx\n  push r8\n  push r9\n"                                                       \
	"  sub rsp, 0x68\n"                                                                                    \
	"  movdqu [rsp+0x20], xmm0\n  movdqu [rsp+0x30], xmm1\n  movdqu [rsp+0x40], xmm2\n  movdqu [rsp+0x50], xmm3\n" \
	"  mov ecx, " #N "\n"                                                                                  \
	"  lea rdx, [rsp+0x68]\n"                                                                              \
	"  call lf_log\n"                                                                                      \
	"  movdqu xmm0, [rsp+0x20]\n  movdqu xmm1, [rsp+0x30]\n  movdqu xmm2, [rsp+0x40]\n  movdqu xmm3, [rsp+0x50]\n" \
	"  add rsp, 0x68\n"                                                                                    \
	"  pop r9\n  pop r8\n  pop rdx\n  pop rcx\n"                                                           \
	"  jmp qword ptr [rip + lf_orig + " #N "*8]\n"

asm(".intel_syntax noprefix\n"
    ".text\n"
    LF_STUB(0) LF_STUB(1) LF_STUB(2) LF_STUB(3) LF_STUB(4) LF_STUB(5) LF_STUB(6) LF_STUB(7) LF_STUB(8)
    ".att_syntax prefix\n");

extern "C" void LfStub0() asm("lf_stub0");
extern "C" void LfStub1() asm("lf_stub1");
extern "C" void LfStub2() asm("lf_stub2");
extern "C" void LfStub3() asm("lf_stub3");
extern "C" void LfStub4() asm("lf_stub4");
extern "C" void LfStub5() asm("lf_stub5");
extern "C" void LfStub6() asm("lf_stub6");
extern "C" void LfStub7() asm("lf_stub7");
extern "C" void LfStub8() asm("lf_stub8");
void (*const kStubs[])() = { LfStub0, LfStub1, LfStub2, LfStub3, LfStub4, LfStub5, LfStub6, LfStub7, LfStub8 };
static_assert(sizeof(kStubs) / sizeof(kStubs[0]) == kWatchCount);

const char* ThreadSide(uint32_t tid) {
	if (tid == g_tickTid.load(std::memory_order_relaxed)) {
		return "server";
	}
	if (tid == g_frameTid.load(std::memory_order_relaxed)) {
		return "client";
	}
	return "other ";
}

std::string Where(uint64_t address) {
	char text[48];
	if (address >= g_exeBase && address < g_exeBase + 0x4000000) {
		snprintf(text, sizeof(text), "game+0x%llx", static_cast<unsigned long long>(address - g_exeBase));
	} else if (address >= 0xc0de5000000ull && address < 0xc0de5000000ull + 0x2000000) {
		snprintf(text, sizeof(text), "D2RCore+0x%llx", static_cast<unsigned long long>(address - 0xc0de5000000ull));
	} else {
		snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(address));
	}
	return text;
}

std::string EventLine(const Event& e) {
	std::string line;
	Add(line, "%s %s %-32s", Stamp(e.at, false).c_str(), ThreadSide(e.tid), kWatches[e.watch].name);
	const int kind = kWatches[e.watch].kind;
	if (kind == kReceive) {
		Add(line, " client 0x%llx", static_cast<unsigned long long>(e.extra));
		if (e.hasRaw) {
			line += " bytes";
			for (uint8_t b : e.raw) {
				Add(line, " %02x", b);
			}
		}
	} else {
		Add(line, " item %u stat %d value %d", e.itemId, e.stat, e.value);
		if (kind == kSetUnit || kind == kSetList) {
			Add(line, " (was %d) layer %llu", e.before, static_cast<unsigned long long>(e.extra & 0xffff));
		} else if (kind == kSend) {
			Add(line, " layer %llu (as 32 bits 0x%08x%s), client %s", static_cast<unsigned long long>(e.extra & 0xffff), e.layer32,
			    (e.layer32 >> 16) != 0 ? " - UPPER HALF NOT ZERO" : "", (e.extra >> 32) != 0 ? "yes" : "NONE");
		} else if (kind == kAssignSend) {
			Add(line, " client %s", (e.extra >> 32) != 0 ? "yes" : "NONE");
		}
	}
	Add(line, "  from %s\n", Where(e.caller).c_str());
	return line;
}

// Frame thread: the new events to the file (never from inside a hook).
void DrainEvents() {
	if (!g_netOn.load(std::memory_order_relaxed)) {
		return;
	}
	std::string out;
	{
		const TraceLocked lock;
		if (g_eventNext - g_eventDrained > kEvents) {
			Add(out, "  (%u events were dropped: more than %d between two looks)\n", g_eventNext - g_eventDrained - kEvents, kEvents);
			g_eventDrained = g_eventNext - kEvents;
		}
		for (; g_eventDrained != g_eventNext; ++g_eventDrained) {
			if (g_eventLines.load() >= 100000) {
				g_eventDrained = g_eventNext;
				break;
			}
			out += EventLine(g_events[g_eventDrained % kEvents]);
			g_eventLines.fetch_add(1);
		}
	}
	if (!out.empty()) {
		SaveText(g_eventFile, out, true);
	}
}

// Under g_traceLock: the last events for one item, for a mismatch report.
void AddEvents(std::string& out, uint32_t id) {
	if (!g_netOn.load()) {
		return;
	}
	std::vector<const Event*> mine;
	const uint32_t first = g_eventNext > kEvents ? g_eventNext - kEvents : 0;
	for (uint32_t i = first; i != g_eventNext; ++i) {
		const Event& e = g_events[i % kEvents];
		if (e.itemId == id && kWatches[e.watch].kind != kReceive) {
			mine.push_back(&e);
		}
	}
	const size_t from = mine.size() > 40 ? mine.size() - 40 : 0;
	Add(out, "  D2RLoader stat calls for this item (last %zu of %zu kept):\n", mine.size() - from, mine.size());
	for (size_t i = from; i < mine.size(); ++i) {
		out += "    " + EventLine(*mine[i]);
	}
	// the client's packets around the moment the copies parted
	int receives = 0;
	for (uint32_t i = first; i != g_eventNext; ++i) {
		receives += kWatches[g_events[i % kEvents].watch].kind == kReceive;
	}
	Add(out, "  item stat packets the client received (all items): %d kept, see repair-events.log\n", receives);
}

void InstallNet() {
	int ok = 0;
	std::string failed;
	const D2RL::PluginApi*   api   = g_ctx->GetApi();
	const D2RL::PatchWriteFn write = api != nullptr ? D2RL::ApiPatchWrite(api) : nullptr;
	if (write == nullptr) {
		LogF("repair trace: no patch writes in this loader; D2RLoader's stat functions are not watched");
		return;
	}
	for (int i = 0; i < kWatchCount; ++i) {
		uint64_t current = 0;
		if (!SafeReadBytes(g_exeBase + kWatches[i].slot, &current, sizeof(current)) || current == 0) {
			failed += std::string(failed.empty() ? "" : ", ") + kWatches[i].name;
			continue;
		}
		LfOrig[i]             = current;
		const uint64_t target = reinterpret_cast<uint64_t>(kStubs[i]);
		if (!write(g_ctx, kWatches[i].slot, &current, sizeof(current), target, sizeof(target))) {
			LfOrig[i] = 0;
			failed += std::string(failed.empty() ? "" : ", ") + kWatches[i].name;
			continue;
		}
		++ok;
	}
	g_eventFile = g_outDir + L"\\repair-events.log";
	std::string opening;
	Add(opening, "======== Lag Finder %s repair events, session started %s ========\n"
	             "Durability (stat 72) and quantity (stat 70) of equipped items, every call into D2RLoader's stat code that touches them;\n"
	             "server = the game thread, client = the frame thread. Plus every item stat packet the client receives.\n\n",
	    kVersion, Stamp(Now(), true).c_str());
	SaveText(g_eventFile, opening, true);
	g_netOn.store(ok > 0);
	LogF("repair trace: watching %d of %d D2RLoader stat functions%s%s", ok, kWatchCount, failed.empty() ? "" : "; not watched: ", failed.c_str());
}

// ---- the experiment: write the wear send's layer as 32 bits ----
// 0x441b10's usual path (durability still above 0) writes the send's layer argument with
// `mov WORD PTR [rsp+0x28],si` (66 89 74 24 28), leaving the upper 16 bits as whatever was on
// the stack; the repair path and the other sends write all 32 bits. esi is 0 there (xor esi,esi
// at 0x441c46), so `mov DWORD PTR [rsp+0x28],esi; nop` (89 74 24 28 90) stores the same layer 0
// cleanly. Only with repair_layer_fix = true; off by default.
constexpr uint64_t kLayerStoreRva = 0x441c4b;
constexpr uint8_t  kLayerStoreOld[] = { 0x66, 0x89, 0x74, 0x24, 0x28 };
constexpr uint8_t  kLayerStoreNew[] = { 0x89, 0x74, 0x24, 0x28, 0x90 };

// The same store for charges used (0x436860 area, send at 0x4369de with stat 204): the layer is
// the skill (bp) and the slot was just filled with a pointer (0x436984), so its upper half is
// never zero. ebp = movsx of the 16-bit skill id (0x33e080 -> mov ebp,eax at 0x4368e8); after
// that only bp is changed, so for every real skill (0..32767) ebp's upper half is 0 and
// `mov DWORD PTR [rsp+0x28],ebp; nop` (89 6c 24 28 90) stores the 16-bit layer zero-extended.
constexpr uint64_t kChargeStoreRva   = 0x4369c9;
constexpr uint8_t  kChargeStoreOld[] = { 0x66, 0x89, 0x6c, 0x24, 0x28 };
constexpr uint8_t  kChargeStoreNew[] = { 0x89, 0x6c, 0x24, 0x28, 0x90 };

void ApplyLayerFix() {
	const D2RL::PluginApi*   api   = g_ctx->GetApi();
	const D2RL::PatchBytesFn patch = api != nullptr ? D2RL::ApiPatchBytes(api) : nullptr;
	if (patch == nullptr || !patch(g_ctx, kLayerStoreRva, kLayerStoreOld, sizeof(kLayerStoreOld), kLayerStoreNew, sizeof(kLayerStoreNew))) {
		LogF("repair layer fix: NOT applied (0x441c4b is not the expected code, or patches are refused)");
	} else {
		LogF("repair layer fix: applied - weapon/armour wear now sends its layer as 32 bits (0x441c4b)");
	}
	if (patch == nullptr || !patch(g_ctx, kChargeStoreRva, kChargeStoreOld, sizeof(kChargeStoreOld), kChargeStoreNew, sizeof(kChargeStoreNew))) {
		LogF("repair layer fix: charges NOT fixed (0x4369c9 is not the expected code, or patches are refused)");
	} else {
		LogF("repair layer fix: applied - charges used now send their layer as 32 bits (0x4369c9)");
	}
}

// At load; returns what to log.
std::string Start() {
	if (g_threads == nullptr) {
		return "repair trace: off (no thread service)";
	}
	uint32_t ntAt = 0, stamp = 0;
	if (!SafeReadBytes(g_exeBase + 0x3c, &ntAt, sizeof(ntAt)) || !SafeReadBytes(g_exeBase + ntAt + 8, &stamp, sizeof(stamp)) || stamp != kKnownImage) {
		return "repair trace: off (written for game image 6ab3782c only)";
	}
	if (g_ctx->QueryService(&g_inventory) != D2RL::ServiceQueryResult::Success
	    || !D2RL::HasInventoryServiceField(g_inventory, offsetof(D2RL::InventoryService, getLocalPlayer) + sizeof(void*))) {
		g_inventory = nullptr;
		return "repair trace: off (no inventory service)";
	}
	if (g_ctx->QueryService(&g_items) != D2RL::ServiceQueryResult::Success
	    || !D2RL::HasItemServiceField(g_items, offsetof(D2RL::ItemService, editNativeItem) + sizeof(void*))) {
		g_items = nullptr;
		return "repair trace: off (no item service)";
	}
	g_file = g_outDir + L"\\repair-trace.log";
	std::string opening;
	Add(opening, "======== Lag Finder %s repair trace, session started %s ========\n\n", kVersion, Stamp(Now(), true).c_str());
	SaveText(g_file, opening, true);
	InstallWearHook();
	InstallNet();
	g_on.store(true);
	return "repair trace: on (equipped items compared about 12 times a second; disagreements go to repair-trace.log)";
}

}

}
