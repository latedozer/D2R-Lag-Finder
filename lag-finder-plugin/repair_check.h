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
constexpr uint32_t kKnownImage   = 0x6AB3782C; // the image the addresses below are for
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
	if (g_units.rva == 0 || !SafeReadBytes(g_exeBase + g_units.rva + 4 * 0x400, buckets, sizeof(buckets))) {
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
			if (!SafeReadBytes(unit + g_units.next, &unit, sizeof(unit))) {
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

// ---- the layer fix (repair_layer_fix) --------------------------------------------------------
//
// 0.5.0-0.5.3 also had a repair trace (repair_trace: both copies of every equipped item about 12
// times a second, a watch hook on the weapon wear routine 0x441b10 and the "wide net" over
// D2RLoader's stat functions). It found the cause on 2026-11-21 and was taken out in 0.6.0.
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

}
