// Hackbook Radeon: lets Apple's own drivers run every card of the Radeon RX 6000 series.
//
// Apple's drivers know the RX 6600 and RX 6800 (Navi 23 and 21), and large parts already know the other two chips of the
// series: Navi 22 (RX 6700) and Navi 24 (RX 6400, 6500 XT). This plug-in for Lilu fills the gaps in memory: entries in
// Apple's tables, AMD's published firmware, and for the small Navi 24 the parts that this chip does not have.
// It writes nothing at all unless the PC has such a card, and unless every place looks exactly as expected.
//
// Sources: AMD's open Linux driver (MIT) and Apple's binaries. See ../README.md.
#include <Headers/kern_api.hpp>
#include <Headers/kern_devinfo.hpp>
#include <Headers/kern_iokit.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#define LILU_CUSTOM_IOKIT_INIT 1
#include <Headers/plugin_start.hpp>
#include <libkern/OSKextLib.h>
#include <mach/thread_act.h>
#include <pexpert/pexpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pci/IOPCIDevice.h>
#include "firmware.hpp"
#include "start_values.hpp"
#include <sys/vnode.h>

static uint32_t offsetsOff;   // how often the Metal driver's page has been changed
#ifndef LOG
#include <Headers/kern_file.hpp>
#include <sys/mount.h>
#include <sys/vnode_if.h>

// What the driver says goes to the screen. macOS can't show the saved messages of a driver that OpenCore adds, so with
// -radeondbg it also goes into a file of its own: after a black screen that file is all there is.
static char said[65536];
static size_t saidEnd;
__attribute__((format(printf, 1, 2))) static void LOG(const char *format, ...) {
	char text[256];
	va_list values;
	va_start(values, format);
	vsnprintf(text, sizeof(text), format, values);
	va_end(values);
	if (lilu_get_interrupts_enabled()) IOLog("HackbookRadeon: %s\n", text);
	uint64_t time;
	absolutetime_to_nanoseconds(mach_absolute_time(), &time);
	char line[300];
	snprintf(line, sizeof(line), "%5llu.%03llu %s\n", time / 1000000000, time / 1000000 % 1000, text);
	auto size = strlen(line);
	auto at = __atomic_fetch_add(&saidEnd, size, __ATOMIC_RELAXED);
	if (at + size <= sizeof(said)) lilu_os_memcpy(said + at, line, size);
}

// Writes the file, down to the disk: the next thing may be that somebody switches the PC off.
static bool writeSaid(size_t size) {
	auto context = vfs_context_create(nullptr);
	vnode_t file {NULLVP};
	auto error = vnode_open("/private/var/log/HackbookRadeon.txt", O_TRUNC | O_CREAT | FWRITE | O_NOFOLLOW, 0644, VNODE_LOOKUP_NOFOLLOW, &file, context);
	if (!error) {
		// Opening like this does not empty the file, and an earlier start may have left a longer one.
		struct vnode_attr empty;
		VATTR_INIT(&empty);
		VATTR_SET(&empty, va_data_size, 0);
		vnode_setattr(file, &empty, context);
		error = FileIO::writeFileData(said, 0, size, file, context);
		if (!error) error = VNOP_FSYNC(file, MNT_WAIT, context);
		vnode_close(file, FWASWRITTEN, context);
	}
	vfs_context_rele(context);
	return !error;
}

static void tellOffsets() {
	static bool told;
	if (told || !__atomic_load_n(&offsetsOff, __ATOMIC_RELAXED)) return;
	told = true;
	LOG("picture offsets: switched off in the Metal driver");
}

// Tells which graphics parts macOS has started.
static void tellParts() {
	static const char *kinds[] {"IOAccelerator", "IOFramebuffer"};
	static char before[arrsize(kinds)][200];
	for (size_t kind = 0; kind < arrsize(kinds); kind++) {
		char now[200] {};
		auto matching = IOService::serviceMatching(kinds[kind]);
		if (!matching) continue;
		if (auto found = IOService::getMatchingServices(matching)) {
			while (auto part = OSDynamicCast(IOService, found->getNextObject())) {
				strlcat(now, " ", sizeof(now));
				strlcat(now, part->getMetaClass()->getClassName(), sizeof(now));
			}
			found->release();
		}
		matching->release();
		if (!strcmp(now, before[kind])) continue;
		strlcpy(before[kind], now, sizeof(before[kind]));
		LOG("%s:%s", kinds[kind], now[0] ? now : " none");
	}
}

static void keep(void *, wait_result_t) {
	size_t written {0};
	IOSleep(12000);   // not before macOS is far enough up; what is said earlier waits in memory
	for (int round = 0; round < 6000; round++) {   // ten minutes
		IOSleep(100);
		if (round % 20 == 0) tellParts();
		if (round % 20 == 0) tellOffsets();
		if (round % 10 == 0 && round < 1200) LOG("alive");   // the last one tells when the PC froze
		auto size = min(__atomic_load_n(&saidEnd, __ATOMIC_RELAXED), sizeof(said));
		if (size != written && writeSaid(size)) written = size;   // fails until macOS has opened the disk
	}
	thread_terminate(current_thread());
}
static void keepSaid() {
	thread_t thread;
	if (checkKernelArgument("-radeondbg") && kernel_thread_start(keep, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
#endif

static constexpr uint32_t Family = 0x8f;             // Navi
static constexpr uint32_t AnyRevision = 0xdeadcafe;  // Apple's own sign for it
static constexpr uint32_t AnyBoard = 0xffffffff;     // the same in the list of capabilities

// What is different from chip to chip.
struct Chip {
	const char *name;
	uint32_t number;                       // 21 to 24
	uint32_t revision;                     // the number that Apple's library and display driver use
	uint32_t kind;                         // Apple's kind of card, which decides about the video firmware
	uint32_t graphics;                     // version of the 3D part if it needs AMD's firmware: 0xa0302 is 10.3.2
	const Part *parts; size_t partCount;   // AMD's firmware
	const Security *security;
	const StartValue *startValues;
	bool small;                            // one shader engine, one copy engine, no video, two displays
};
static const Chip chips[] {
	{"RX 6800 family (Navi 21)", 21, 0x28, 6, 0, nullptr, 0, nullptr, nullptr, false},
	{"RX 6700 family (Navi 22)", 22, 0x32, 8, 0xa0302, navi22::graphicsParts, arrsize(navi22::graphicsParts), navi22::securityParts, navi22::startValues, false},
	{"RX 6600 family (Navi 23)", 23, 0x3c, 8, 0, nullptr, 0, nullptr, nullptr, false},
	{"RX 6400 family (Navi 24)", 24, 0x46, 8, 0xa0305, navi24::graphicsParts, arrsize(navi24::graphicsParts), navi24::securityParts, navi24::startValues, true},
};
static constexpr size_t SecurityParts = 4;
static_assert(arrsize(navi22::securityParts) == SecurityParts && arrsize(navi24::securityParts) == SecurityParts, "four parts");

// All card numbers of the series, from AMD's open driver. `apple`: macOS offers this one to its drivers itself.
struct Card { uint16_t device; uint8_t chip; bool apple; };
static const Card series[] {
	{0x73a0, 21, false}, {0x73a1, 21, false}, {0x73a2, 21, true}, {0x73a3, 21, true}, {0x73a5, 21, false}, {0x73a8, 21, false},
	{0x73a9, 21, false}, {0x73ab, 21, true}, {0x73ac, 21, false}, {0x73ad, 21, false}, {0x73ae, 21, false}, {0x73af, 21, false},
	{0x73bf, 21, true},
	{0x73c0, 22, false}, {0x73c1, 22, false}, {0x73c3, 22, false}, {0x73da, 22, false}, {0x73db, 22, false}, {0x73dc, 22, false},
	{0x73dd, 22, false}, {0x73de, 22, false}, {0x73df, 22, false},
	{0x73e0, 23, true}, {0x73e1, 23, false}, {0x73e2, 23, false}, {0x73e3, 23, true}, {0x73e8, 23, false}, {0x73e9, 23, false},
	{0x73ea, 23, false}, {0x73eb, 23, false}, {0x73ec, 23, false}, {0x73ed, 23, false}, {0x73ef, 23, false}, {0x73ff, 23, true},
	{0x7420, 24, false}, {0x7421, 24, false}, {0x7422, 24, false}, {0x7423, 24, false}, {0x7424, 24, false}, {0x743f, 24, false},
};

static const char *pathLibrary[] {"/System/Library/Extensions/AMDRadeonX6000HWServices.kext/Contents/PlugIns/AMDRadeonX6000HWLibs.kext/Contents/MacOS/AMDRadeonX6000HWLibs"};
static const char *pathGraphics[] {"/System/Library/Extensions/AMDRadeonX6000.kext/Contents/MacOS/AMDRadeonX6000"};
static const char *pathDisplay[] {"/System/Library/Extensions/AMDRadeonX6000Framebuffer.kext/Contents/MacOS/AMDRadeonX6000Framebuffer"};
static const char *pathPolicy[] {"/System/Library/Extensions/AppleGraphicsControl.kext/Contents/PlugIns/AppleGraphicsDevicePolicy.kext/Contents/MacOS/AppleGraphicsDevicePolicy"};
enum { Library, Graphics, Display, Policy, Kexts };
static KernelPatcher::KextInfo kexts[Kexts] {
	{"com.apple.kext.AMDRadeonX6000HWLibs", pathLibrary, 1, {}, {}, KernelPatcher::KextInfo::Unloaded},
	{"com.apple.kext.AMDRadeonX6000", pathGraphics, 1, {}, {}, KernelPatcher::KextInfo::Unloaded},
	{"com.apple.kext.AMDRadeonX6000Framebuffer", pathDisplay, 1, {}, {}, KernelPatcher::KextInfo::Unloaded},
	{"com.apple.driver.AppleGraphicsDevicePolicy", pathPolicy, 1, {true}, {}, KernelPatcher::KextInfo::Unloaded},
};

// What happened, for `ioreg -c HackbookRadeon`. The service may start later than the changes are made.
static struct {
	const char *card {"not looked yet"};
	const char *kexts[Kexts] {"not loaded", "not loaded", "not loaded", "not loaded"};
	const Chip *chip {nullptr};
	uint32_t device {0}, board {0};
	bool apple {false};   // macOS offers the card to its drivers itself
} state;
static IOService *service;

static void tell() {
	auto to = service;
	if (!to) return;
	to->setProperty("Card", state.card);
	to->setProperty("Card number", state.device, 32);
	to->setProperty("Library", state.kexts[Library]);
	to->setProperty("Graphics", state.kexts[Graphics]);
	to->setProperty("Display", state.kexts[Display]);
	to->setProperty("Board check", state.kexts[Policy]);
}

// `radeontrial=<card number>`: a try in a macOS without the card.
static uint32_t trial() {
	uint32_t device {0};
	return PE_parse_boot_argn("radeontrial", &device, sizeof(device)) ? device : 0;
}

// Only for a trial: once macOS is up, asks it for Apple's drivers, which nothing else would load without a card.
static void askForDrivers(void *, wait_result_t) {
	IOSleep(60000);
	for (size_t which = 0; which < Policy; which++) {
		auto answer = OSKextLoadKextWithIdentifier(kexts[which].id);
		for (int again = 0; answer == kOSKextReturnDeferred && again < 24; again++) {   // macOS is still busy with its start
			IOSleep(5000);
			answer = OSKextLoadKextWithIdentifier(kexts[which].id);
		}
		LOG("trial: asked for %s, answer %x", kexts[which].id, answer);
		for (int wait = 0; wait < 10 && !strcmp(state.kexts[which], "not loaded"); wait++) IOSleep(3000);
	}
	tell();
	LOG("trial: library %s, graphics %s, display %s, board check %s", state.kexts[Library], state.kexts[Graphics], state.kexts[Display], state.kexts[Policy]);
	thread_terminate(current_thread());
}

class EXPORT PRODUCT_NAME : public IOService {
	OSDeclareDefaultStructors(PRODUCT_NAME)
public:
	bool start(IOService *provider) override {
		if (!IOService::start(provider)) return false;
		service = this;
		tell();
		thread_t thread;
		if (trial() && kernel_thread_start(askForDrivers, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
		return true;
	}
	void stop(IOService *provider) override {
		service = nullptr;
		IOService::stop(provider);
	}
};
OSDefineMetaClassAndStructors(PRODUCT_NAME, IOService)

// All changes for one of Apple's drivers. Nothing is written before every one was found and checked.
class Changes {
	static constexpr size_t Most = 128, Longest = 80;
	struct Change { uint8_t *at; uint8_t length; uint8_t bytes[Longest]; };
	Change *list {nullptr};
	size_t count {0};
	KernelPatcher &patcher;
	const size_t index;
	const mach_vm_address_t start;

public:
	const char *fault {nullptr};

	Changes(KernelPatcher &patcher, size_t index, mach_vm_address_t start)
		: patcher(patcher), index(index), start(start) {
		list = Buffer::create<Change>(Most);
		if (!list) fault = "no memory";
	}
	~Changes() { if (list) Buffer::deleter(list); }

	bool good() const { return !fault; }
	void fail(const char *why) {
		if (!fault) fault = why;
	}

	// A symbol of Apple's driver. Its end can't be checked: macOS keeps the data of its drivers apart from their code.
	uint8_t *find(const char *symbol) {
		if (!good()) return nullptr;
		auto at = patcher.solveSymbol(index, symbol);
		if (patcher.getError() != KernelPatcher::Error::NoError || !at || at < start) {
			patcher.clearError();
			LOG("%s was not found", symbol);
			fail("a part of the driver was not found");
			return nullptr;
		}
		return reinterpret_cast<uint8_t *>(at);
	}

	void write(void *at, const void *bytes, size_t length) {
		if (!good()) return;
		if (!at || length > Longest || count == Most) return fail("a change does not fit");
		auto &change = list[count++];
		change.at = static_cast<uint8_t *>(at);
		change.length = static_cast<uint8_t>(length);
		lilu_os_memcpy(change.bytes, bytes, length);
	}
	template <typename T>
	void put(void *at, T value) { write(at, &value, sizeof(T)); }

	// Changes a few bytes of a function. They must be there once and only once within `reach` bytes.
	template <size_t N>
	void code(const char *symbol, size_t reach, const uint8_t (&from)[N], const uint8_t (&to)[N]) {
		auto at = find(symbol);
		if (!at) return;
		uint8_t *place {nullptr};
		for (size_t i = 0; i + N <= reach; i++) {
			if (memcmp(at + i, from, N) != 0) continue;
			if (place) return fail(symbol);
			place = at + i;
		}
		if (!place) return fail(symbol);
		write(place, to, N);
	}

	// A place in a part of the driver that has no names. -1 stands for any byte. It must be there once and only once.
	template <size_t N>
	uint8_t *only(const int16_t (&pattern)[N], uint8_t *from, size_t size, const char *why) {
		if (!good()) return nullptr;
		uint8_t *place {nullptr};
		for (size_t i = 0; i + N <= size; i++) {
			size_t same = 0;
			while (same < N && (pattern[same] < 0 || pattern[same] == from[i + same])) same++;
			if (same < N) continue;
			if (place) { fail(why); return nullptr; }
			place = from + i;
		}
		if (!place) fail(why);
		return place;
	}

	bool any() const { return count != 0; }
	bool apply() {
		if (!good()) return false;
		if (!count) return true;
		if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) {
			fail("the memory stays closed");
			return false;
		}
		for (size_t i = 0; i < count; i++)
			lilu_os_memcpy(list[i].at, list[i].bytes, list[i].length);
		MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
		LOG("%lu changes made", count);
		return true;
	}
};

// The security processor starts the card with these four parts. Apple's driver asks this function for each of them
// before it takes its own copy, and Apple's answer is always "there is none".
// On macOS 26 that answer is shared: Apple's build keeps one copy of all functions that only return the same number, so
// other parts of the driver arrive here too, with anything in `name`. A real request names the part with a text that
// lies in the library's own code.
static uintptr_t libraryStart;
static uint32_t (*orgGetExternalFirmware)(void *, void *, const char *);
static uint32_t getExternalFirmware(void *context, void *to, const char *name) {
	if (to && name && reinterpret_cast<uintptr_t>(name) - libraryStart < 0x500000) {
		for (size_t i = 0; i < SecurityParts; i++) {
			auto &part = state.chip->security[i];
			if (strcmp(name, part.name) != 0) continue;
			lilu_os_memcpy(to, part.data, part.size);
			LOG("%s goes to the card", name);
			return 0;
		}
	}
	return orgGetExternalFirmware(context, to, name);
}

// `_gc_10_3_4_…`: Apple's entry for one part of the graphics firmware.
struct GraphicsEntry {
	const char *version;
	uint32_t feature, size;
	uint64_t kept[2];
	const uint8_t *data;
	uint64_t more[2];
};
static_assert(sizeof(GraphicsEntry) == 56, "Apple's entry has 56 bytes");

// `_smu_11_0_7_ucode`: the same for the power firmware.
struct PowerEntry { uint32_t version, size; const uint8_t *data; };
static_assert(sizeof(PowerEntry) == 16, "Apple's entry has 16 bytes");

// A row of `_DeviceCapabilityTbl`: which blocks a chip has.
struct ChipRow {
	uint64_t family, revision, device, stepping, board;
	const void *blocks, *fewBlocks, *attributes, *startValues, *doorbells;
};
static_assert(sizeof(ChipRow) == 80, "Apple's row has 80 bytes");

struct CapabilityRow {
	uint32_t family, device, stepping, revision, board, zero;
	const void *capabilities, *skeleton;
};
static_assert(sizeof(CapabilityRow) == 40, "Apple's row has 40 bytes");

struct StartValues { uint64_t block; const StartValue *values; uint64_t end[2]; };
static StartValues graphicsStartValues {0xb, nullptr, {0, 0}};

// One entry of a list like `_swipInfoNavi23`: a block of the chip, how many of it there are, and where.
struct Block { uint64_t number, count; const void *map; };
static_assert(sizeof(Block) == 24, "Apple's entry has 24 bytes");
static constexpr size_t Blocks = 20;
static Block smallBlocks[Blocks];
enum : uint64_t { FirstBlock = 3, CopyBlock = 2, VideoBlock = 9, PictureBlock = 15 };

// Where an instruction points to that names its goal by the distance. `at` is the place of that distance.
static uint8_t *goal(uint8_t *at) {
	int32_t distance;
	lilu_os_memcpy(&distance, at, sizeof(distance));
	return at + sizeof(distance) + distance;
}

// Rows for the card in Apple's two lists of chips, where it has none.
static void rows(Changes &changes, const Chip &chip) {
	constexpr size_t Rows = 269, CapabilityRows = 507;
	bool big = chip.number == 21;
	auto chipRows = reinterpret_cast<ChipRow *>(changes.find("_DeviceCapabilityTbl"));
	auto capabilityRows = reinterpret_cast<CapabilityRow *>(changes.find("__ZL20CAIL_ASIC_CAPS_TABLE"));
	auto blocks = reinterpret_cast<const Block *>(changes.find(big ? "_swipInfoNavi21" : "_swipInfoNavi23"));
	auto capability = changes.find(big ? "__ZL23CAIL_DDI_CAPS_NAVI21_A0" : "__ZL23CAIL_DDI_CAPS_NAVI23_A0");
	auto twoLists = reinterpret_cast<const void **>(changes.find(big ? "_navi21GoldenRegisterSettings" : "_navi23GoldenRegisterSettings"));
	if (!changes.good()) return;

	const ChipRow *like {nullptr};
	ChipRow *free[2] {};
	size_t freeCount {0};
	bool known {false};
	for (size_t i = 0; i < Rows; i++) {
		auto &row = chipRows[i];
		if (row.family == Family && row.blocks == blocks && row.startValues == twoLists && !like) like = &row;
		if (row.family == Family && row.device == state.device && (row.board == state.board || row.board == AnyRevision)) known = true;
		if (chip.parts && row.family == Family && row.revision == chip.revision) return changes.fail("macOS knows this card itself");
		if (row.family != Family && row.family != 0 && freeCount < 2) free[freeCount++] = &row;   // cards that this library is never used for
	}
	const CapabilityRow *likeCapability {nullptr};
	CapabilityRow *freeCapability[2] {};
	size_t freeCapabilities {0};
	bool knownCapability {false};
	for (size_t i = 0; i < CapabilityRows; i++) {
		auto &row = capabilityRows[i];
		if (row.family == Family && row.capabilities == capability && !likeCapability) likeCapability = &row;
		if (row.family == Family && row.device == state.device && (row.board == state.board || row.board == AnyBoard)) knownCapability = true;
		if (row.family != Family && row.family != 0 && freeCapabilities < 2) freeCapability[freeCapabilities++] = &row;
	}
	if (!like || freeCount < 2 || !likeCapability || freeCapabilities < 2) return changes.fail("the lists of chips are different");
	if (state.apple && known) return;   // Apple's own card, complete

	// Navi 21 was made in two steps, which have numbers of their own.
	// RX 6750 GRE 10GB shares 0x73ff with Navi 23, so keep its row tied to its own board revision.
	bool exact = state.device == 0x73ff && chip.number == 22;
	for (uint32_t step = 0; step < (big ? 2 : 1); step++) {
		if (!known) {
			ChipRow row = *like;
			row.revision = chip.revision + step;
			row.device = state.device;
			row.stepping = big ? step : AnyRevision;
			row.board = exact ? state.board : AnyRevision;
			if (chip.small) row.blocks = smallBlocks;
			changes.put(free[step], row);
		}
		if (!knownCapability) {
			CapabilityRow row = *likeCapability;
			row.device = state.device;
			row.revision = chip.revision + step;
			row.stepping = step;
			row.board = exact ? state.board : AnyBoard;
			changes.put(freeCapability[step], row);
		}
	}
	// Diagnostic: Apple has two lists of start values for Navi 23. Only the second is replaced below; show both.
	if (chip.startValues && checkKernelArgument("-radeondbg")) {
		for (int i = 0; i < 2; i++) {
			auto list = reinterpret_cast<const StartValues *>(twoLists[i]);
			if (reinterpret_cast<uintptr_t>(list) < 0xffffff8000000000ULL || reinterpret_cast<uintptr_t>(list->values) < 0xffffff8000000000ULL) {
				LOG("start list %d: none", i);
				continue;
			}
			LOG("start list %d: block %llx", i, list->block);
			for (size_t n = 0; n < 80 && list->values[n].place != 0xffffffff; n++)
				LOG("start %d: %x/%x mask %08x value %08x", i, list->values[n].place, list->values[n].segment, list->values[n].mask, list->values[n].value);
		}
	}
	if (chip.startValues) {
		graphicsStartValues.values = chip.startValues;
		changes.put(twoLists + 1, static_cast<const void *>(&graphicsStartValues));
	}

	// The small chip: one copy engine, and no video. AMD's chip can play video, but not record it, and Apple's driver
	// only knows blocks that do both.
	if (chip.small) {
		size_t used = 0, video = 0, copy = 0;
		bool end = false;
		for (size_t i = 0; i < Blocks && !end; i++) {
			auto block = blocks[i];
			end = block.number == 0;
			if (block.number == VideoBlock || block.number == PictureBlock) { video++; continue; }
			if (block.number == CopyBlock && block.count == 2) { copy++; block.count = 1; }
			smallBlocks[used++] = block;
		}
		if (blocks[0].number != FirstBlock || !end || video != 2 || copy != 1) return changes.fail("the list of blocks is different");
	}
}

// The kind of card, which decides about the video firmware.
static void kind(Changes &changes, const Chip &chip) {
	constexpr size_t Kinds = 84;
	struct Kind { uint32_t device, kind; };
	auto kinds = reinterpret_cast<Kind *>(changes.find("__ZL15deviceTypeTable"));
	if (!kinds) return;
	Kind *mine {nullptr}, *free {nullptr};
	for (size_t i = 0; i < Kinds; i++) {
		if (kinds[i].device == state.device) mine = &kinds[i];
		if (kinds[i].kind == 7) free = &kinds[i];   // Navi 22, which gets nothing from Apple
	}
	if (mine && mine->kind == chip.kind) return;
	if (!mine) mine = free;
	if (!mine || mine->kind != 7) return changes.fail("the kinds of cards are different");
	changes.put(mine, Kind {state.device, chip.kind});
}

// AMD's firmware for the 3D part: Apple's entries of 10.3.4 (Navi 23) show it, and are taken for this chip.
static void graphicsFirmware(Changes &changes, const Chip &chip) {
	bool oneEngine = true;
	for (size_t i = 0; i < chip.partCount; i++) {
		auto &part = chip.parts[i];
		if (!strcmp(part.name, "smc")) continue;
		if (!strcmp(part.name, "se1_tap_delays")) oneEngine = false;
		char symbol[64];
		snprintf(symbol, sizeof(symbol), "_gc_10_3_4_%s", part.name);
		auto entry = reinterpret_cast<GraphicsEntry *>(changes.find(symbol));
		if (!entry) return;
		if (entry->size == 0 || entry->size > 0x80000 || !entry->version || entry->version[0] != '#') return changes.fail("a firmware entry is different");
		GraphicsEntry ours = *entry;
		ours.data = part.data;
		ours.size = part.size;
		if (part.versioned) {
			ours.version = part.version;
			ours.feature = part.feature;
		}
		changes.put(entry, ours);
	}
	static const uint8_t is1034[] {0x3d, 0x04, 0x03, 0x0a, 0x00};   // cmp eax, 0xa0304
	uint8_t isOurs[] {0x3d, static_cast<uint8_t>(chip.graphics), 0x03, 0x0a, 0x00};
	changes.code("_gc_set_fw_entry_info", 0x200, is1034, isOurs);

	// AMD publishes no `rlcp_ucode`, and Linux starts the card without it: its place in the list gets "nothing here",
	// as two other places have it. So does the second shader engine of a chip that has only one.
	// The list of jumps stands right after the function: 19 of them, part 12 is `rlcp_ucode`, part 18 the second engine.
	auto choose = changes.find("_gc_10_3_4_get_fw_constants");
	if (!choose) return;
	static const uint8_t jump[] {0x48, 0x63, 0x04, 0x81, 0x48, 0x01, 0xc8, 0xff, 0xe0};   // movsxd rax, [rcx+rax*4]; add rax, rcx; jmp rax
	int32_t *jumps {nullptr};
	for (size_t i = 7; i < 0x100 && !jumps; i++) {
		if (memcmp(choose + i, jump, sizeof(jump)) != 0) continue;
		if (choose[i - 7] != 0x48 || choose[i - 6] != 0x8d || choose[i - 5] != 0x0d) break;   // lea rcx, [rip + …]
		auto list = goal(choose + i - 4);
		if (list > choose + i && list + 19 * sizeof(int32_t) <= choose + 0x400) jumps = reinterpret_cast<int32_t *>(list);
	}
	if (!jumps || jumps[8] != jumps[11] || jumps[12] == jumps[8] || jumps[18] == jumps[8]) return changes.fail("the list of firmware parts is different");
	changes.put(&jumps[12], jumps[8]);
	if (oneEngine) changes.put(&jumps[18], jumps[8]);
}

// Power control: Apple already runs these chips like Navi 21, only with the other firmware.
static void powerFirmware(Changes &changes, const Chip &chip) {
	auto power = reinterpret_cast<PowerEntry *>(changes.find("_smu_11_0_7_ucode"));
	if (!power) return;
	const Part *mine {nullptr};
	for (size_t i = 0; i < chip.partCount; i++)
		if (!strcmp(chip.parts[i].name, "smc")) mine = &chip.parts[i];
	if (!mine || power->size != mine->size || !power->data) return changes.fail("the power firmware has another size");
	changes.put(power, PowerEntry {mine->number, mine->size, mine->data});
	// It also names another number for the same interface, so that this comparison would stop the card.
	static const uint8_t mustBe40[] {0x83, 0xfe, 0x40, 0x75, 0xa7}, maybe[] {0x83, 0xfe, 0x40, 0x90, 0x90};   // cmp esi, 0x40; jne
	changes.code("_smu_11_0_7_check_fw_version", 0xa0, mustBe40, maybe);
	if (!chip.small) return;

	// Navi 24 has a longer table of power settings (`PPTable_beige_goby_t`): 0x760 bytes in place of 0x684. The part about
	// the board, with its voltage regulators, begins at 0x61c in place of 0x540. It is the same 0x124 bytes for both, so
	// they are copied in one piece, as Linux does it, and the rest of Apple's function is left out.
	static const uint8_t length[] {0x48, 0xc7, 0x40, 0x78, 0x84, 0x06, 0x00, 0x00}, longer[] {0x48, 0xc7, 0x40, 0x78, 0x60, 0x07, 0x00, 0x00};
	changes.code("_smu_11_0_7_core_initialize_smc_tables", 0x40, length, longer);
	static const int16_t copy[] {0x0f, 0x85, -1, -1, 0x00, 0x00,          // jne to the end
		0x49, 0x8d, 0xbe, 0x62, 0x08, 0x00, 0x00,                         // lea rdi, [r14 + 0x862]: 0x322 + 0x540
		0x48, 0x8d, 0x9d, 0xc4, 0xfe, 0xff, 0xff,                         // lea rbx, the board's data
		0xba, 0x80, 0x00, 0x00, 0x00, 0x48, 0x89, 0xde,                   // mov edx, 0x80; mov rsi, rbx
		0xe8, -1, -1, -1, -1, 0x8a, 0x83, 0x80, 0x00, 0x00, 0x00};        // call memcpy; the next single byte
	auto board = changes.find("_smu_11_0_7_append_vbios_pptable");
	if (!board) return;
	auto at = changes.only(copy, board, 0xc0, "the code for the board's power settings is different");
	if (!at) return;
	changes.put<uint32_t>(at + 9, 0x322 + 0x61c);
	changes.put<uint32_t>(at + 21, 0x124);
	auto after = at + 33;
	uint8_t leave[] {0xe9, 0, 0, 0, 0, 0x90};   // jmp to the end
	auto distance = static_cast<int32_t>(goal(at + 2) - (after + 5));
	lilu_os_memcpy(leave + 1, &distance, sizeof(distance));
	changes.write(after, leave, sizeof(leave));
}

static void library(Changes &changes) {
	auto &chip = *state.chip;
	rows(changes, chip);
	if (!state.apple) kind(changes, chip);
	if (!chip.parts) return;
	graphicsFirmware(changes, chip);
	powerFirmware(changes, chip);
}

// The 3D driver goes on calling every one of these chips Navi 23. This number only reaches its memory layout, which is the
// same for the whole series, and Apple's Metal, which has settings for Navi 21 and 23 and stops at any other number.
// The small chip lacks a second copy engine and the video part.
static constexpr auto MacOS26 = static_cast<KernelVersion>(25);   // macOS 26
static void graphics(Changes &changes) {
	// Do not make them: after the first copy engine, the function is done. (test r14, r14; je; mov edi, 0x248 becomes
	// mov al, 1; jmp to the end.)
	static const uint8_t second[] {0x4c, 0x89, 0xb3, 0xb8, 0x03, 0x00, 0x00, 0x4d, 0x85, 0xf6, 0x74, 0x45, 0xbf, 0x48, 0x02, 0x00, 0x00};
	static const uint8_t done[] {0x4c, 0x89, 0xb3, 0xb8, 0x03, 0x00, 0x00, 0x4d, 0x85, 0xf6, 0x74, 0x45, 0xb0, 0x01, 0xeb, 0x43, 0x90};
	auto make = changes.find("__ZN32AMDRadeonX6000_AMDNavi23Hardware17allocateHWEnginesEv");
	static const uint8_t end[] {0x31, 0xc0, 0x5b, 0x41, 0x5e, 0x5d, 0xc3};   // xor eax, eax; pop rbx; …
	if (make && memcmp(make + 0x91, end, sizeof(end)) != 0) changes.fail("the way to make engines is different");
	if (make && memcmp(make + 0x40, second, sizeof(second)) != 0) changes.fail("the way to make engines is different");
	if (make) changes.write(make + 0x40, done, sizeof(done));
	// Start one of them, not two: lea r14, [rax*2 + 2].
	static const uint8_t two[] {0x4c, 0x8d, 0x34, 0x45, 0x02, 0x00, 0x00, 0x00}, one[] {0x4c, 0x8d, 0x34, 0x45, 0x01, 0x00, 0x00, 0x00};
	changes.code("__ZN26AMDRadeonX6000_AMDHardware14startHWEnginesEv", 0x40, two, one);
	// Work for a copy engine goes to one of the two in turn; here always to the first. (and esi, ebx; inc esi)
	static const uint8_t inTurn[] {0x21, 0xde, 0xff, 0xc6}, first[] {0x31, 0xf6, 0xff, 0xc6};
	changes.code("__ZN28AMDRadeonX6000_AMDRTHardware12getHWChannelE18_eAMD_CHANNEL_TYPE11SS_PRIORITYj", 0x70, inTurn, first);
	// Diagnostic: after a failed start Apple's driver logs into an event log that `stop` has already removed, and panics.
	// Leave out that log entry and return the result. (mov r15, [rbx+0x1ea0] becomes mov eax, r13d; jmp to the end)
	static const uint8_t logEnd[] {0x4c, 0x8b, 0xbb, 0xa0, 0x1e, 0x00, 0x00}, skip[] {0x44, 0x89, 0xe8, 0xeb, 0x78, 0x90, 0x90};
	// Tahoe's build of the same function keeps the result in r15b and reaches this place two bytes further in the way it
	// goes. (mov r12, [rbx+0x1ea0]; call … becomes mov eax, r15d; jmp to the end)
	// The pattern starts one instruction early, which stays: the same load occurs once more in the function.
	static const uint8_t logEnd26[] {0x45, 0x31, 0xff, 0x4c, 0x8b, 0xa3, 0xa0, 0x1e, 0x00, 0x00, 0xe8},
		skip26[] {0x45, 0x31, 0xff, 0x44, 0x89, 0xf8, 0xe9, 0x83, 0x00, 0x00, 0x00};
	auto accelerator = "__ZN37AMDRadeonX6000_AMDGraphicsAccelerator5startEP9IOService";
	if (getKernelVersion() >= MacOS26)
		changes.code(accelerator, 0x700, logEnd26, skip26);
	else
		changes.code(accelerator, 0x700, logEnd, skip);
}

static void display(Changes &changes, uint8_t *start, size_t size) {
	auto &chip = *state.chip;
	static const uint8_t navi23[] {0xb8, 0x3c, 0x00, 0x00, 0x00};   // mov eax, 0x3c
	uint8_t mine[] {0xb8, static_cast<uint8_t>(chip.revision), 0x00, 0x00, 0x00};
	changes.code("__ZNK32AMDRadeonX6000_AmdAsicInfoNavi2327getEnumeratedRevisionNumberEv", 0xb, navi23, mine);
	if (!chip.small) return;

	// The display part of Navi 24 (3.0.3) is the one of Navi 23 (3.0.2) with two of everything in place of five.
	// First, the places that ask "is it 0x3c to 0x45?" also take 0x46.
	const char *why = "the display code is different";
	static const int16_t version[] {0x83, 0xc0, 0xc4, 0x83, 0xf8, 0x0a, 0xb8, 0x0f, 0x00, 0x00, 0x00, 0x0f, 0x43, 0xc1};
	static const int16_t clocks[] {0x83, 0xc1, 0xc4, 0x83, 0xf9, 0x0a, 0x0f, 0x83, -1, -1, -1, -1, 0x41, 0x8b, 0x85, 0xa8, 0x02, 0x00, 0x00};
	static const int16_t controller[] {0x83, 0xc0, 0xc4, 0x31, 0xc9, 0x83, 0xf8, 0x0a, 0x83, 0xd1, 0x03};
	static const int16_t memory[] {0x83, 0xc0, 0xd8, 0x83, 0xf8, 0x1d, 0x77, 0x08};
	// `memory` is the end of the clock manager. Its start has the same question, "is it 0x28 to 0x45?". Without this, 0x46 gets
	// a clock manager with no table of clocks, and the driver panics in `AmdDalHelper::powerUp`. Linux builds it like Navi 21.
	static const int16_t manager[] {0x41, 0x83, 0xc5, 0xd8, 0x4c, 0x89, 0xf7, 0x48, 0x89, 0xc6, 0x4c, 0x89, 0xfa, 0x4c, 0x89, 0xe1,
		0x41, 0x83, 0xfd, 0x1d, 0x0f, 0x87};
	// The display's setup asks "is it 0x28 to 0x45?" once more before it takes its table of limits. Without this, 0x46 gets
	// "not valid soc bounding box" and goes on without one.
	static const int16_t bounds[] {0x8b, 0x48, 0x34, 0x83, 0xc1, 0xd8, 0x83, 0xf9, 0x1e, 0x0f, 0x83};
	if (auto at = changes.only(bounds, start, size, why)) changes.put<uint8_t>(at + 8, 0x1f);
	if (auto at = changes.only(version, start, size, why)) changes.put<uint8_t>(at + 5, 0x14);
	if (auto at = changes.only(clocks, start, size, why)) changes.put<uint8_t>(at + 5, 0x14);
	if (auto at = changes.only(controller, start, size, why)) changes.put<uint8_t>(at + 7, 0x14);
	if (auto at = changes.only(memory, start, size, why)) changes.put<uint8_t>(at + 5, 0x27);
	if (auto at = changes.only(manager, start, size, why)) changes.put<uint8_t>(at + 19, 0x27);

	// The colour conversion on the way out of the card is the one block whose registers sit elsewhere on 3.0.3: four
	// further on. With Navi 23's table the numbers land in the wrong registers and the screen gets wrong colours.
	// The table has a line of six (five screens and a blank) for the mode and for the first and last register of each of
	// the two matrices. Navi 24 has two screens.
	static const int16_t matrix[] {0x95, 0x95, 0x00, 0x00, 0xa2, 0x95, 0x00, 0x00, 0xaf, 0x95, 0x00, 0x00, 0xbc, 0x95, 0x00, 0x00, 0xc9, 0x95, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x96, 0x95, 0x00, 0x00, 0xa3, 0x95, 0x00, 0x00};
	static const int16_t format[] {0x2f, 0x93, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x94, 0x95, 0x00, 0x00};
	if (auto at = changes.only(matrix, start, size, why))
		for (size_t line = 0; line < 5; line++)
			for (size_t screen = 0; screen < 2; screen++) {
				auto place = at + line * 24 + screen * 4;
				uint32_t number;
				lilu_os_memcpy(&number, place, sizeof(number));
				changes.put<uint32_t>(place, number + 4);
			}
	if (auto at = changes.only(format, start, size, why)) changes.put<uint32_t>(at + 8, 0x9598);

	// Then the numbers: how many screens, pipes, encoders and so on this chip has.
	static const int16_t pool[] {0x48, 0x8d, 0x0d, -1, -1, -1, -1, 0x49, 0x89, 0x8d, 0x68, 0x04, 0x00, 0x00,   // the list of numbers
		0x48, 0x8d, 0x0d, -1, -1, -1, -1, 0x49, 0x89, 0x8d, 0x60, 0x04, 0x00, 0x00,
		0x48, 0xb9, 0x05, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0x49, 0x89, 0x8d, 0xa8, 0x02, 0x00, 0x00,   // pipes
		0x41, 0xc7, 0x85, 0x78, 0x03, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00};                                     // mixers
	auto at = changes.only(pool, start, size, why);
	if (!at) return;
	static const uint32_t five[] {5, 5, 5, 5, 5, 0, 1, 5, 16, 5, 0, 1, 2, 0}, two[] {2, 2, 2, 2, 2, 0, 1, 2, 16, 2, 0, 1, 1, 0};
	auto numbers = goal(at + 3);
	if (memcmp(numbers, five, sizeof(five)) != 0) return changes.fail(why);
	changes.write(numbers, two, sizeof(two));
	changes.put<uint32_t>(at + 30, 2);
	changes.put<uint32_t>(at + 52, 2);
	static const int16_t sources[] {0x41, 0xc7, 0x85, 0xc0, 0x03, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00};   // clock sources
	if (auto place = changes.only(sources, at, 0x600, why)) changes.put<uint32_t>(place + 7, 2);
	// The table of limits for the calculation of bandwidth: two units that compress, and never four pipes for one screen.
	static const int16_t limits[] {0x48, 0x8d, 0x35, -1, -1, -1, -1, 0x48, 0x8d, 0x15, -1, -1, -1, -1, 0xb9, 0x05, 0x00, 0x00, 0x00, 0xe8};
	auto place = changes.only(limits, at, 0x600, why);
	if (!place) return;
	auto table = goal(place + 10);
	uint32_t units, together;
	lilu_os_memcpy(&units, table + 0x1c, sizeof(units));
	lilu_os_memcpy(&together, table + 0x104, sizeof(together));
	if (units != 5 || together != 0x101) return changes.fail(why);
	changes.put<uint32_t>(table + 0x1c, 2);
	changes.put<uint8_t>(table + 0x104, 0);

	// This chip can't switch single parts of the display off, and has no registers for it. Linux gives it four empty
	// functions. Here all four become the `ret` at the end of the function that sets them.
	static const int16_t gates[] {0x48, 0x8d, 0x0d, -1, -1, -1, -1, 0x48, 0x89, 0x88, 0xe8, 0x00, 0x00, 0x00,
		0x48, 0x8d, 0x0d, -1, -1, -1, -1, 0x48, 0x89, 0x88, 0xf0, 0x00, 0x00, 0x00,
		0x48, 0x8d, 0x0d, -1, -1, -1, -1, 0x48, 0x89, 0x88, 0xf8, 0x00, 0x00, 0x00, 0x48, 0x83, 0xc4, 0x08, 0x5b, 0x5d, 0xc3};
	static const uint8_t empty[] {0x48, 0x8d, 0x0d, 0x29, 0x00, 0x00, 0x00,                           // lea rcx, the last byte
		0x48, 0x89, 0x88, 0xe0, 0x00, 0x00, 0x00, 0x48, 0x89, 0x88, 0xe8, 0x00, 0x00, 0x00,
		0x48, 0x89, 0x88, 0xf0, 0x00, 0x00, 0x00, 0x48, 0x89, 0x88, 0xf8, 0x00, 0x00, 0x00,
		0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
	static_assert(arrsize(gates) == sizeof(empty) + 7 && 7 + 0x29 == arrsize(gates) - 1, "the goal is the last byte");
	if (auto gate = changes.only(gates, start, size, why)) changes.write(gate, empty, sizeof(empty));
}

// macOS leaves the screens of a card black if the Mac model that the PC gives has another card. It looks the model up by the
// name "board-id". With another name it finds none, and leaves the card alone. WhateverGreen can do the same first.
// Apple's list does not have the MacPro7,1, so its board check finds nothing anyway and stays as it is.
static void policy(Changes &changes, uint8_t *start, size_t size) {
	if (strncmp("Mac-27AD2F918AE68F61", BaseDeviceInfo::get().boardIdentifier, 21) == 0) return;
	static const int16_t name[] {'D', 'e', 'f', 'a', 'u', 'l', 't', 0, 'b', 'o', 'a', 'r', 'd', '-', 'i', -1, 0, 'n', 'o', 'n', 'e', 0};
	auto at = changes.only(name, start, size, "the board check is different");
	if (!at || at[15] == 'x') return;
	if (at[15] != 'd') return changes.fail("the board check is different");
	changes.put<uint8_t>(at + 15, 'x');
}

// Diagnostic: says how each of Apple's startup steps ended. With -radeondbg this also goes into HackbookRadeon.txt,
// because these messages don't show up in the log that macOS keeps.
#define TRACE(name, params, args) \
	static bool (*org_##name) params; \
	static bool trace_##name params { \
		bool ok = org_##name args; \
		LOG("step " #name " %s", ok ? "ok" : "FAILED"); \
		return ok; \
	}
TRACE(ttl, (void *a, void *b), (a, b))
TRACE(allocate, (void *a), (a))
TRACE(engines, (void *a), (a))
TRACE(hardware, (void *a, void *b, void *c, void *d, void *e, void *f), (a, b, c, d, e, f))
#undef TRACE

// `-radeonno3d` leaves the 3D driver unstarted, to tell whether a freeze comes from it or from the display driver.
static bool (*org_accelerator)(void *, void *);
static bool trace_accelerator(void *a, void *b) {
	if (checkKernelArgument("-radeonno3d")) {
		LOG("3D driver left off");
		return false;
	}
	bool ok = org_accelerator(a, b);
	LOG("step accelerator %s", ok ? "ok" : "FAILED");
	return ok;
}

// A hang inside this step would leave no trace, so it is announced first, with time for that to reach the file.
static bool (*org_startEngines)(void *);
static bool trace_startEngines(void *a) {
	LOG("step startEngines begins");
	if (checkKernelArgument("-radeondbg")) IOSleep(5000);
	bool ok = org_startEngines(a);
	LOG("step startEngines %s", ok ? "ok" : "FAILED");
	return ok;
}

// `graphics` does not make the video engine of the small chip, but the hardware still says that there is one. Apple's
// start then asks for it, gets nothing and gives up. Bytes 0x84 and 0x87 of what slot 0x158 returns are these two answers.
static bool (*org_channels)(void *, bool);
static bool trace_channels(void *a, bool b) {
	bool ok = org_channels(a, b);
	LOG("step channels %s", ok ? "ok" : "FAILED");
	auto hardware = *reinterpret_cast<void **>(static_cast<uint8_t *>(a) + 0x1a38);
	if (ok && hardware) {
		auto ask = reinterpret_cast<uint8_t *(*)(void *)>((*reinterpret_cast<void ***>(hardware))[0x158 / 8]);
		if (auto has = ask(hardware)) {
			LOG("video flags were %u %u, now off", has[0x84], has[0x87]);
			has[0x84] = has[0x87] = 0;
		}
	}
	return ok;
}

// Apple's start calls stop when it gives up, while everything it made is still there. The places below are from the code of
// that start function. Slot 0x2a0 is the yes/no question to the hardware that comes after the channels.
static mach_vm_address_t appleStart, appleStartEngines;
static void (*org_stop)(void *, void *);
static void trace_stop(void *a, void *b) {
	auto me = static_cast<uint8_t *>(a);
	auto has = [me](size_t at) { return *reinterpret_cast<void **>(me + at) ? "yes" : "NO"; };
	LOG("check: hardware %s, first memory %s, second memory %s, power service %s", has(0x1a38), has(0x19f8), has(0x1fa8), has(0x1f40));
	LOG("check: field dc8 %x, flags %x", *reinterpret_cast<uint32_t *>(me + 0xdc8), me[0x1e88]);
	if (auto hardware = *reinterpret_cast<mach_vm_address_t **>(me + 0x1a38)) {
		auto question = (*reinterpret_cast<mach_vm_address_t **>(hardware))[0x2a0 / 8];
		LOG("check: slot 2a0 %s startHWEngines, at start%+lld", question == appleStartEngines ? "is" : "is NOT",
		    static_cast<long long>(question - appleStart));
	}
	org_stop(a, b);
}

// What comes after a good start. The arguments and the result are handed on unread.
#define AFTER(name) \
	static uint64_t (*org_##name)(void *, void *, void *, void *, void *, void *); \
	static uint64_t trace_##name(void *a, void *b, void *c, void *d, void *e, void *f) { \
		LOG("step " #name " begins"); \
		if (checkKernelArgument("-radeondbg") && lilu_get_interrupts_enabled()) IOSleep(500); \
		auto result = org_##name(a, b, c, d, e, f); \
		LOG("step " #name " returned %llx", result & 0xff); \
		return result; \
	}
AFTER(deviceStart)
AFTER(powerUpHW)
AFTER(powerUp)
AFTER(powerUpEngines)
AFTER(pm4PowerUp)
#undef AFTER

// How the parts of the card think its memory is laid out: the 3D part, and the copy engine. They should agree.
// Read with Apple's own routine, at a moment when Apple itself reads the first of these.
static uint64_t (*orgLayout)(void *);
static uint64_t traceLayout(void *me) {
	auto result = orgLayout(me);
	static int times;
	if (checkKernelArgument("-radeondbg") && times++ < 2) {
		auto hardware = static_cast<uint8_t *>(me);
		auto base = *reinterpret_cast<uint32_t *>(hardware + 0x206c4);
		auto registers = *reinterpret_cast<void **>(hardware + 0x368);
		auto read = reinterpret_cast<uint32_t (*)(void *, uint32_t)>((*reinterpret_cast<void ***>(registers))[0x118 / 8]);
		LOG("layout: Apple's driver uses %08x", *reinterpret_cast<uint32_t *>(hardware + 0x170));
		LOG("layout: 3D %08x, read %08x", read(registers, base + 0x13de), read(registers, base + 0x13e2));
		LOG("layout: copy %08x, read %08x", read(registers, base + 0x1e), read(registers, base + 0x1f));
	}
	return result;
}

static void trace(KernelPatcher &patcher, size_t index, mach_vm_address_t start, size_t size) {
	appleStart = patcher.solveSymbol(index, "__ZN37AMDRadeonX6000_AMDGraphicsAccelerator5startEP9IOService", start, size);
	patcher.clearError();
	appleStartEngines = patcher.solveSymbol(index, "__ZN26AMDRadeonX6000_AMDHardware14startHWEnginesEv", start, size);
	patcher.clearError();
	KernelPatcher::RouteRequest requests[] {
		{"__ZN28AMDRadeonX6000_AMDRTHardware13initializeTtlEP16_GART_PARAMETERS", trace_ttl, org_ttl},
		{"__ZN32AMDRadeonX6000_AMDNavi23Hardware17allocateHWEnginesEv", trace_allocate, org_allocate},
		{"__ZN26AMDRadeonX6000_AMDHardware19initializeHWEnginesEv", trace_engines, org_engines},
		{"__ZN26AMDRadeonX6000_AMDHardware4initEP11IOPCIDeviceP28AMDRadeonX6000_IAMDHWHandlerRjP16_GART_PARAMETERSP14_FB_PARAMETERS", trace_hardware, org_hardware},
		{"__ZN37AMDRadeonX6000_AMDGraphicsAccelerator19createAccelChannelsEb", trace_channels, org_channels},
		{"__ZN26AMDRadeonX6000_AMDHardware14startHWEnginesEv", trace_startEngines, org_startEngines},
		{"__ZN37AMDRadeonX6000_AMDGraphicsAccelerator5startEP9IOService", trace_accelerator, org_accelerator},
	};
	if (!patcher.routeMultiple(index, requests, arrsize(requests), start, size)) {
		patcher.clearError();
		LOG("the step markers could not be set");
	} else {
		LOG("step markers set");
	}

	KernelPatcher::RouteRequest layout {"__ZN31AMDRadeonX6000_AMDGFX10Hardware10initHWInfoEv", traceLayout, orgLayout};
	if (!patcher.routeMultiple(index, &layout, 1, start, size)) {
		patcher.clearError();
		LOG("the memory layout can't be shown");
	}

	// One at a time: if one can't be set, the others stay.
#define AFTER(symbol, name) {symbol, trace_##name, org_##name}
	KernelPatcher::RouteRequest after[] {
		AFTER("__ZN29AMDRadeonX6000_AMDAccelDevice11deviceStartEv", deviceStart),
		AFTER("__ZN37AMDRadeonX6000_AMDGraphicsAccelerator9powerUpHWEv", powerUpHW),
		AFTER("__ZN32AMDRadeonX6000_AMDNavi23Hardware7powerUpEv", powerUp),
		AFTER("__ZN26AMDRadeonX6000_AMDHardware16powerUpHWEnginesEv", powerUpEngines),
		AFTER("__ZN32AMDRadeonX6000_AMDGFX10PM4Engine7powerUpEv", pm4PowerUp),
	};
#undef AFTER
	for (size_t i = 0; i < arrsize(after); i++) {
		if (patcher.routeMultiple(index, &after[i], 1, start, size)) continue;
		patcher.clearError();
		LOG("marker %lu after the start could not be set", i);
	}

	// On its own, so that the step markers stay if this one can't be set.
	KernelPatcher::RouteRequest stop {"__ZN37AMDRadeonX6000_AMDGraphicsAccelerator4stopEP9IOService", trace_stop, org_stop};
	if (!patcher.routeMultiple(index, &stop, 1, start, size)) {
		patcher.clearError();
		LOG("the stop check could not be set");
	} else {
		LOG("stop check set");
	}
}

// Markers for the display driver's start, set with -radeondbg. Arguments and results are handed on unread.
using Step = uint64_t (*)(void *, void *, void *, void *, void *, void *);
static constexpr size_t Steps = 17;
static Step orgStep[Steps];
static const char *stepName[Steps] {"Controller start", "Controller initializeInternals", "Controller setupHwServices", "Controller createFbStubs", "Controller createLinks", "Controller setupLinks", "Controller powerUp", "ControllerNavi2 start", "ControllerNavi2 checkBootLoaderPostCode", "ControllerNavi2 setupBootWatermarks", "ControllerNavi23 createControllerCoreServices", "ControllerNavi23 createControllerServices", "Framebuffer start", "Framebuffer enableController", "Framebuffer initializeBootDisplay", "Framebuffer doPowerStateChange", "Framebuffer programDisplayMode"};
template <size_t n>
static uint64_t step(void *a, void *b, void *c, void *d, void *e, void *f) {
	LOG("display %s begins", stepName[n]);
	if (checkKernelArgument("-radeondbg") && lilu_get_interrupts_enabled()) IOSleep(500);   // time for the line to reach the disk
	auto result = orgStep[n](a, b, c, d, e, f);
	LOG("display %s done %llx", stepName[n], result & 0xffffffff);
	return result;
}

static void pauseForLog() {
	if (checkKernelArgument("-radeondbg") && lilu_get_interrupts_enabled()) IOSleep(300);
}

// What the card's driver tells macOS about the screen's memory. macOS panics in `initFB` right after it has asked.
static IODeviceMemory *(*orgAperture)(void *, int);
static IODeviceMemory *traceAperture(void *me, int aperture) {
	auto range = orgAperture(me, aperture);
	static int said {0};
	if (said++ < 12) {
		IOByteCount part {0};
		uint64_t address = range ? range->getPhysicalSegment(0, &part, kIOMemoryMapperNone) : 0;
		LOG("screen memory %d: at %llx, length %llx", aperture, address, range ? static_cast<uint64_t>(range->getLength()) : 0);
		pauseForLog();
	}
	return range;
}
static IODeviceMemory *(*orgVram)(void *);
static IODeviceMemory *traceVram(void *me) {
	auto range = orgVram(me);
	static int said {0};
	if (said++ < 6) LOG("card memory: length %llx", range ? static_cast<uint64_t>(range->getLength()) : 0);
	return range;
}
static IOReturn (*orgPixels)(void *, int, int, int, IOPixelInformation *);
static IOReturn tracePixels(void *me, int mode, int depth, int aperture, IOPixelInformation *pixels) {
	auto result = orgPixels(me, mode, depth, aperture, pixels);
	static int said {0};
	if (pixels && said++ < 12) {
		LOG("screen %u x %u, %u bytes a line, %u bits, result %x", pixels->activeWidth, pixels->activeHeight,
		    pixels->bytesPerRow, pixels->bitsPerPixel, result);
		pauseForLog();
	}
	return result;
}

// What the driver finds on each connector. The numbers are read from Apple's own record of the link: +0x18 the connector,
// +0x4c what changed, +0x54 connected or not, +0x58 the kind of signal.
static uint32_t (*orgHpd)(void *);
static uint32_t traceHpd(void *me) {
	auto result = orgHpd(me);
	static int said {0};
	if (said++ < 12) LOG("connector %x: plug pin %u", *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(me) + 0x18), result & 0xff);
	return result;
}
// The card's own settings for its output path, read once when the picture has been up for a while. The numbers are
// positions in the card's register space (DCN 3.0.3, from the Linux driver's headers). Only what is not zero is logged.
static IOService *cardDevice;
static const struct { uint16_t at, count; } outputRegisters[] {
	{0x3aa5, 3}, {0x3aa9, 13}, {0x3abb, 2}, {0x3b2c, 10}, {0x3b81, 3}, {0x3b85, 13},
	{0x3b97, 2}, {0x3c08, 10}, {0x4185, 2}, {0x418a, 1}, {0x418f, 13}, {0x419d, 18},
	{0x41e0, 30}, {0x4200, 1}, {0x4247, 1}, {0x424a, 1}, {0x4291, 3}, {0x4295, 8},
	{0x429f, 1}, {0x42ce, 3}, {0x42d4, 5}, {0x42f0, 2}, {0x42f5, 1}, {0x42fa, 13},
	{0x4308, 18}, {0x434b, 30}, {0x436b, 1}, {0x43b2, 1}, {0x43b5, 1}, {0x43fc, 3},
	{0x4400, 8}, {0x440a, 1}, {0x4439, 3}, {0x443f, 5}, {0x4cfc, 12}, {0x4d09, 1},
	{0x4d44, 3}, {0x4d49, 1}, {0x4d4c, 1}, {0x4d56, 12}, {0x4d63, 1}, {0x4d9e, 3},
	{0x4da3, 1}, {0x4da6, 1}, {0x4f8a, 8}, {0x4f9a, 8}, {0x4fea, 1}, {0x4fef, 6},
	{0x5001, 1}, {0x5004, 2}, {0x501c, 1}, {0x501e, 2}, {0x506a, 1}, {0x506f, 6},
	{0x5081, 1}, {0x5084, 2}, {0x509c, 1}, {0x509e, 2}, {0x554b, 1}, {0x554e, 1},
	{0x5550, 34}, {0x5597, 6}, {0x559e, 5}, {0x55a4, 2}, {0x564b, 1}, {0x564e, 1},
	{0x5650, 34}, {0x5697, 6}, {0x569e, 5}, {0x56a4, 2}, {0x9000, 14}, {0x9020, 14},
	{0x9100, 1}, {0x9103, 1}, {0x914a, 2}, {0x9180, 1}, {0x9183, 1}, {0x91ca, 2},
	{0x9580, 8}, {0x9599, 26},
};
static void readOutput() {
	auto device = OSDynamicCast(IOPCIDevice, cardDevice);
	if (!device || !checkKernelArgument("-radeondbg")) return;
	auto map = device->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
	if (!map) {
		LOG("the card's registers could not be reached");
		return;
	}
	auto registers = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
	char line[200];
	int used = 0;
	LOG("output registers begin");
	for (auto &run : outputRegisters) {
		for (uint32_t at = run.at; at < static_cast<uint32_t>(run.at) + run.count; at++) {
			if ((at + 1) * sizeof(uint32_t) > map->getLength()) continue;
			auto value = registers[at];
			if (!value) continue;
			used += snprintf(line + used, sizeof(line) - used, " %x=%x", at, value);
			if (used > 160) {
				LOG("reg%s", line);
				used = 0;
			}
		}
	}
	if (used) LOG("reg%s", line);
	LOG("output registers end");
	map->release();
}

// Apple's driver looks at its connectors while it starts, but only a plug or unplug afterwards makes it say that a monitor
// is there. With `-radeonconnect` the driver's own routine for a new plug is run once for the monitor that was there from
// the start, some time after macOS is up.
static void *interrupts;        // Apple's interrupt manager
static IOWorkLoop *workLoop;    // the one its interrupts are handled on
static void *presentLink;       // the connector that had a monitor at the start
static bool monitorGiven;       // a screen already has one
static bool (*handlePlug)(void *, uint32_t, int);
static uint32_t (*plugSource)(void *);
static uint64_t (*orgInterrupts)(void *, IOWorkLoop *);
static uint64_t traceInterrupts(void *me, IOWorkLoop *loop) {
	interrupts = me;
	workLoop = loop;
	return orgInterrupts(me, loop);
}
static IOReturn replayPlug(OSObject *, void *, void *, void *, void *) {
	auto source = plugSource(presentLink);
	LOG("running the plug routine for pin %u", source);
	auto done = handlePlug(interrupts, source, 1);
	LOG("plug routine done: %d", done);
	return kIOReturnSuccess;
}
static void replayLater(void *, wait_result_t) {
	uint32_t seconds {5};   // `radeonwait=15` if the screen stays black
	PE_parse_boot_argn("radeonwait", &seconds, sizeof(seconds));
	IOSleep(min(seconds, 60U) * 1000);
	if (!monitorGiven && interrupts && workLoop) workLoop->runAction(replayPlug, workLoop);
	IOSleep(20000);
	readOutput();
	thread_terminate(current_thread());
}
static void noteMonitor(void *link) {
	if (presentLink || !handlePlug || !plugSource || !checkKernelArgument("-radeonconnect")) return;
	presentLink = link;
	thread_t thread;
	if (kernel_thread_start(replayLater, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
static IOReturn (*orgDetect)(void *, int, void *);
static IOReturn traceDetect(void *me, int reason, void *status) {
	auto result = orgDetect(me, reason, status);
	if (reason == 0 && result == 0 && static_cast<uint8_t *>(me)[0x54]) noteMonitor(me);
	static int said {0};
	if (said++ < 16) {
		auto link = static_cast<uint8_t *>(me);
		LOG("connector %x: detect (reason %d) result %x, connected %u, signal %x, change %x",
		    *reinterpret_cast<uint32_t *>(link + 0x18), reason, result, link[0x54],
		    *reinterpret_cast<uint32_t *>(link + 0x58), *reinterpret_cast<uint32_t *>(link + 0x4c));
		pauseForLog();
	}
	return result;
}
static IOReturn (*orgOnLink)(void *, uint8_t);
static IOReturn traceOnLink(void *me, uint8_t link) {
	auto result = orgOnLink(me, link);
	static int said {0};
	if (said++ < 12) LOG("screen check on link %u: result %x", link, result);
	return result;
}

// After a plug or unplug, the driver tells the policy side of macOS, and waits for it to say which screen gets the monitor.
// Here nothing does. With `-radeonconnect` this makes the two calls that the policy would make, for the first screen.
struct ScreenMonitor { uint32_t screen, port, stream; };   // port: the connector's number plus one, 0 for none
struct ScreenOnline { uint32_t screen, online; };
using PolicyCall = IOReturn (*)(void *, void *, size_t);
static PolicyCall assignMonitor, setOnline;
static uint32_t (*orgNotify)(void *, int, uint8_t);
static uint32_t traceNotify(void *me, int event, uint8_t link) {
	auto result = orgNotify(me, event, link);
	LOG("link %u change %d: passed on, answer %u", link, event, result & 0xff);
	static int first {-1};   // the link whose monitor the first screen has
	if (!checkKernelArgument("-radeonconnect") || !assignMonitor || !setOnline || link > 1) return result;
	if (event == 0 && first < 0) {
		ScreenMonitor monitor {0, static_cast<uint32_t>(link) + 1, 0};
		ScreenOnline online {0, 1};
		auto given = assignMonitor(me, &monitor, sizeof(monitor));
		auto lit = setOnline(me, &online, sizeof(online));
		LOG("gave link %u to screen 0: result %x, online result %x", link, given, lit);
		if (!given) {
			first = link;
			monitorGiven = true;
		}
	} else if (event == 1 && first == link) {
		ScreenMonitor monitor {0, 0, 0};
		LOG("took link %u from screen 0: result %x", link, assignMonitor(me, &monitor, sizeof(monitor)));
		first = -1;
		monitorGiven = false;
	}
	return result;
}
// The driver asks the policy side to approve each resolution. With nobody there the answer stays blank, which counts as an
// internal error, and macOS ends up with no resolution at all. With `-radeonconnect` a blank answer counts as approval.
static uint32_t (*orgApprove)(void *, uint32_t, void *, void *);
static uint32_t traceApprove(void *me, uint32_t screen, void *timing, void *path) {
	auto result = orgApprove(me, screen, timing, path);
	bool approve = result == 0xe00002c9 && checkKernelArgument("-radeonconnect");
	static int said {0};
	if (said++ < 8) LOG("screen %u: the policy's answer about a resolution was %x%s", screen, result, approve ? ", approved instead" : "");
	return approve ? 0 : result;
}
// How many monitors a screen has: the count it uses now, and the one that is waiting for it.
static uint32_t monitors(void *screen, size_t where) {
	auto record = *reinterpret_cast<uint8_t **>(static_cast<uint8_t *>(screen) + where);
	return record ? *reinterpret_cast<uint32_t *>(record + 0xd0) : 0xffffffff;
}
static IOReturn (*orgChange)(void *);
static IOReturn traceChange(void *me) {
	static int said {0};
	bool say = said++ < 16;
	if (say) {
		LOG("screen %p told of a change: monitors %d, waiting %d", me, monitors(me, 0x81c8), monitors(me, 0x81d0));
		pauseForLog();
	}
	auto result = orgChange(me);
	if (say) LOG("screen %p after it: monitors %d, result %x", me, monitors(me, 0x81c8), result);
	return result;
}

// How macOS builds the list of resolutions: it reads the monitor's data, then asks the driver about each timing.
static IOReturn (*orgTimings)(void *, OSArray *);
static IOReturn traceTimings(void *me, OSArray *timings) {
	auto count = timings ? timings->getCount() : 0;
	auto result = orgTimings(me, timings);
	static int said {0};
	if (said++ < 12) LOG("screen %p given %u timings, result %x", me, count, result);
	return result;
}
static IOReturn (*orgValidate)(void *, void *, uint64_t);
static IOReturn traceValidate(void *me, void *description, uint64_t size) {
	uint32_t width = 0, height = 0, clock = 0;
	if (description && size >= sizeof(IODetailedTimingInformationV2)) {
		auto timing = reinterpret_cast<IODetailedTimingInformationV2 *>(static_cast<uint8_t *>(description) + (size == 0xcc ? 0x2c : 0));
		width = timing->horizontalActive;
		height = timing->verticalActive;
		clock = static_cast<uint32_t>(timing->pixelClock / 1000);
	}
	auto result = orgValidate(me, description, size);
	static int said {0};
	if (said++ < 8) LOG("screen %p timing %u x %u at %u kHz (%llu bytes): result %x", me, width, height, clock, size, result);
	return result;
}
static IOReturn (*orgMode)(void *, int, int);
static IOReturn traceMode(void *me, int mode, int depth) {
	LOG("screen %p set to mode %x depth %d", me, mode, depth);
	pauseForLog();
	auto result = orgMode(me, mode, depth);
	LOG("screen %p set mode result %x", me, result);
	IOPixelInformation pixels {};
	if (!orgPixels(me, mode, depth, 0, &pixels))
		LOG("that mode is %u x %u, %u bits a pixel, %u a colour, format %.63s", pixels.activeWidth, pixels.activeHeight,
		    pixels.bitsPerPixel, pixels.bitsPerComponent, pixels.pixelFormat);
	return result;
}
static IOReturn (*orgDDC)(void *, int, uint32_t, uint32_t, uint32_t, uint8_t *, uint64_t *);
static IOReturn traceDDC(void *me, int connect, uint32_t block, uint32_t type, uint32_t options, uint8_t *data, uint64_t *length) {
	auto result = orgDDC(me, connect, block, type, options, data, length);
	static int said {0};
	if (said++ < 12) LOG("screen %p monitor data block %u: result %x", me, block, result);
	return result;
}
static IOReturn (*orgAsk)(void *, int, uint32_t, uintptr_t *);
static IOReturn traceAsk(void *me, int connect, uint32_t attribute, uintptr_t *value) {
	auto result = orgAsk(me, connect, attribute, value);
	static int said {0};
	if (attribute == 'cchk' && said++ < 16) LOG("screen %p asked if connected: %lu, result %x", me, value ? *value : 0, result);
	return result;
}

// The colour matrix that macOS hands to a screen: three rows for red, green and blue, each with three factors and an
// amount to add, as floating point numbers. They are logged as raw bits. With `-radeonconnect` the card gets a neutral
// one instead, to see whether the wrong colours come from here.
static IOReturn (*orgColours)(void *, const uint32_t *);
static IOReturn traceColours(void *me, const uint32_t *matrix) {
	if (!matrix) return orgColours(me, matrix);
	static int said {0};
	if (said++ < 8)
		for (int row = 0; row < 3; row++)
			LOG("colour matrix row %d: %08x %08x %08x add %08x", row, matrix[row * 4], matrix[row * 4 + 1],
			    matrix[row * 4 + 2], matrix[row * 4 + 3]);
	if (!checkKernelArgument("-radeonconnect")) return orgColours(me, matrix);
	static constexpr uint32_t one = 0x3f800000;
	uint32_t neutral[12] {one, 0, 0, 0, 0, one, 0, 0, 0, 0, one, 0};
	return orgColours(me, neutral);
}

static void traceDisplay(KernelPatcher &patcher, size_t index, mach_vm_address_t start, size_t size) {
#define STEP(n, symbol) {symbol, step<n>, orgStep[n]}
	KernelPatcher::RouteRequest requests[Steps] {
		STEP(0, "__ZN34AMDRadeonX6000_AmdRadeonController5startEP9IOService"),
		STEP(1, "__ZN34AMDRadeonX6000_AmdRadeonController19initializeInternalsEP9IOService"),
		STEP(2, "__ZN34AMDRadeonX6000_AmdRadeonController15setupHwServicesEv"),
		STEP(3, "__ZN34AMDRadeonX6000_AmdRadeonController13createFbStubsEh"),
		STEP(4, "__ZN34AMDRadeonX6000_AmdRadeonController11createLinksEv"),
		STEP(5, "__ZN34AMDRadeonX6000_AmdRadeonController10setupLinksEv"),
		STEP(6, "__ZN34AMDRadeonX6000_AmdRadeonController7powerUpEv"),
		STEP(7, "__ZN39AMDRadeonX6000_AmdRadeonControllerNavi25startEP9IOService"),
		STEP(8, "__ZN39AMDRadeonX6000_AmdRadeonControllerNavi223checkBootLoaderPostCodeEv"),
		STEP(9, "__ZN39AMDRadeonX6000_AmdRadeonControllerNavi219setupBootWatermarksEv"),
		STEP(10, "__ZN40AMDRadeonX6000_AmdRadeonControllerNavi2328createControllerCoreServicesEv"),
		STEP(11, "__ZN40AMDRadeonX6000_AmdRadeonControllerNavi2324createControllerServicesEv"),
		STEP(12, "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer5startEP9IOService"),
		STEP(13, "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer16enableControllerEv"),
		STEP(14, "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer21initializeBootDisplayEv"),
		STEP(15, "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer18doPowerStateChangeENS_15AmdFbPowerStateE"),
		STEP(16, "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer18programDisplayModeEv"),
	};
#undef STEP
	assignMonitor = reinterpret_cast<PolicyCall>(patcher.solveSymbol(index,
		"__ZN30AMDRadeonX6000_AmdAgdcServices20setStreamAssociationEP21AGDCStreamAssociate_tm", start, size));
	setOnline = reinterpret_cast<PolicyCall>(patcher.solveSymbol(index,
		"__ZN30AMDRadeonX6000_AmdAgdcServices11setFbOnlineEP14AGDCFBOnline_tm", start, size));
	if (!assignMonitor || !setOnline) {
		patcher.clearError();
		LOG("the calls to give a screen its monitor were not found");
	}
	handlePlug = reinterpret_cast<bool (*)(void *, uint32_t, int)>(patcher.solveSymbol(index,
		"__ZN34AMDRadeonX6000_AmdInterruptManager13handleHotPlugE13hpd_source_id17AmdFbDetectReason", start, size));
	plugSource = reinterpret_cast<uint32_t (*)(void *)>(patcher.solveSymbol(index,
		"__ZNK22AMDRadeonX6000_AmdLink12getHpdSourceEv", start, size));
	if (!handlePlug || !plugSource) {
		patcher.clearError();
		LOG("the plug routine was not found");
	}
	KernelPatcher::RouteRequest screen[] {
		{"__ZN29AMDRadeonX6000_AmdFbPresenter18saveCscTransactionEP22_AMD_PIPE_COLOR_MATRIX", traceColours, orgColours},
		{"__ZN34AMDRadeonX6000_AmdInterruptManager15startInterruptsEP10IOWorkLoop", traceInterrupts, orgInterrupts},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer16getApertureRangeEi", traceAperture, orgAperture},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer12getVRAMRangeEv", traceVram, orgVram},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer19getPixelInformationEiiiP18IOPixelInformation", tracePixels, orgPixels},
		{"__ZNK22AMDRadeonX6000_AmdLink11getHpdStateEv", traceHpd, orgHpd},
		{"__ZN22AMDRadeonX6000_AmdLink10detectLinkE17AmdFbDetectReasonP18DetectedLinkStatus", traceDetect, orgDetect},
		{"__ZN34AMDRadeonX6000_AmdRadeonController19detectDisplayOnLinkEh", traceOnLink, orgOnLink},
		{"__ZNK30AMDRadeonX6000_AmdAgdcServices16notifyLinkChangeE18AmdLinkChangeEventh", traceNotify, orgNotify},
		{"__ZN30AMDRadeonX6000_AmdAgdcServices20notifyModeValidationEjP28AmdDetailedTimingInformationP16AmdFbDisplayPath", traceApprove, orgApprove},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer16connectionChangeEv", traceChange, orgChange},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer18setDetailedTimingsEP7OSArray", traceTimings, orgTimings},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer22validateDetailedTimingEPvy", traceValidate, orgValidate},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer14setDisplayModeEii", traceMode, orgMode},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer11getDDCBlockEijjjPhPy", traceDDC, orgDDC},
		{"__ZN35AMDRadeonX6000_AmdRadeonFramebuffer25getAttributeForConnectionEijPm", traceAsk, orgAsk},
	};
	for (size_t i = 0; i < arrsize(screen); i++) {
		if (patcher.routeMultiple(index, &screen[i], 1, start, size)) continue;
		patcher.clearError();
		LOG("screen marker %lu could not be set", i);
	}
	for (size_t i = 0; i < Steps && checkKernelArgument("-radeondbg"); i++) {
		if (patcher.routeMultiple(index, &requests[i], 1, start, size)) continue;
		patcher.clearError();
		LOG("display marker %s could not be set", stepName[i]);
	}
}

// `-radeonnodisplay` leaves Apple's display driver unstarted. The card's screens stay dark.
static bool (*org_controller)(void *, void *);
static bool trace_controller(void *, void *) {
	LOG("display driver left off");
	return false;
}

static void loaded(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t start, size_t size) {
	for (size_t which = 0; which < Kexts; which++) {
		if (kexts[which].loadIndex != index) continue;
		Changes changes(patcher, index, start);
		auto text = reinterpret_cast<uint8_t *>(start);
		if (which == Library) library(changes);
		if (which == Graphics) graphics(changes);
		if (which == Display) display(changes, text, size);
		if (which == Policy) policy(changes, text, size);
		if (which == Library && state.chip->parts && changes.good()) {
			libraryStart = start;
			KernelPatcher::RouteRequest request {"_psp_get_external_fw", getExternalFirmware, orgGetExternalFirmware};
			if (!patcher.routeMultiple(index, &request, 1, start, size)) {
				patcher.clearError();
				changes.fail("the way for the security firmware is closed");
			}
		}
		changes.apply();
		if (which == Display && checkKernelArgument("-radeonnodisplay")) {
			KernelPatcher::RouteRequest request {"__ZN34AMDRadeonX6000_AmdRadeonController5startEP9IOService", trace_controller, org_controller};
			if (!patcher.routeMultiple(index, &request, 1, start, size)) {
				patcher.clearError();
				LOG("the display switch could not be set");
			}
		}
		else if (which == Display && changes.good() && (checkKernelArgument("-radeondbg") || checkKernelArgument("-radeonconnect")))
			traceDisplay(patcher, index, start, size);
		if (which == Graphics && changes.good()) trace(patcher, index, start, size);
		state.kexts[which] = !changes.good() ? changes.fault : changes.any() ? "ready" : "nothing to do";
		LOG("%s: %s", kexts[which].id, state.kexts[which]);
		tell();
		return;
	}
}

// RX 6750 GRE 10GB is Navi 22 silicon (36 CU, 160-bit bus) carrying device 0x73ff, revision 0xdf.
static const Card navi22Gre {0x73ff, 22, false};
static const Card *known(uint32_t device, uint32_t board = 0) {
	if (device == 0x73ff && board == 0xdf) return &navi22Gre;
	for (auto &card : series)
		if (card.device == device) return &card;
	return nullptr;
}
static void choose(const Card &card, uint32_t board) {
	for (auto &chip : chips)
		if (chip.number == card.chip) state.chip = &chip;
	state.device = card.device;
	state.board = board;
	state.apple = card.apple;
	state.card = state.chip->name;
}

// Apple's Metal driver gives every picture an offset (pipeBankXor) that says which memory channel its first tile goes
// to. The card uses the whole number, but the part of the same driver that arranges pictures with the processor keeps
// only as many bits as Navi 23 needs. With the four pipes of Navi 24 the number is cut to nothing, so the processor
// and the card disagree about where the tiles are: garbled icons and blurs. Here the function that chooses the offset
// answers zero, which both sides read the same way. It is changed in memory, each time macOS reads its page in.
static mach_vm_address_t orgValidatePage;
// Where the function starts within its page: macOS 15 (24H350) and macOS 26 (25G450). Its bytes are the same in both.
static constexpr size_t OffsetAt[] {0x930, 0x64c};
static const uint8_t offsetFind[] {0x48, 0x8b, 0x4e, 0x40, 0x31, 0xc0, 0xf7, 0xc1, 0x00, 0x18, 0x00, 0x00,
	0x0f, 0x84, 0x46, 0x01, 0x00, 0x00, 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
static const uint8_t offsetZero[] {0x31, 0xc0, 0xc3, 0x40, 0x31, 0xc0, 0xf7, 0xc1, 0x00, 0x18, 0x00, 0x00,   // xor eax, eax; ret
	0x0f, 0x84, 0x46, 0x01, 0x00, 0x00, 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

static void validatePage(vnode_t vp, memory_object_t pager, memory_object_offset_t offset, const void *data, int *validated, int *tainted, int *nx) {
	FunctionCast(validatePage, orgValidatePage)(vp, pager, offset, data, validated, tainted, nx);
	const uint8_t *at {nullptr};
	for (auto place : OffsetAt) {
		auto here = static_cast<const uint8_t *>(data) + place;
		if (!memcmp(here, offsetFind, sizeof(offsetFind))) at = here;
	}
	if (!at) return;   // nearly every page ends here
	char path[MAXPATHLEN];
	int length = MAXPATHLEN;
	static constexpr char Cache[] = "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_x86_64";
	if (vn_getpath(vp, path, &length) || strncmp(path, Cache, sizeof(Cache) - 1)) return;
	if (KernelPatcher::findAndReplace(const_cast<uint8_t *>(at), sizeof(offsetFind), offsetFind, offsetZero))
		__atomic_fetch_add(&offsetsOff, 1, __ATOMIC_RELAXED);
}

static void stopOffsets(KernelPatcher &patcher) {
	if (checkKernelArgument("-radeonnoxor")) return;
	KernelPatcher::RouteRequest request {"_cs_validate_page", validatePage, orgValidatePage};
	if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &request, 1)) {
		LOG("picture offsets: could not watch for the Metal driver, error %d", static_cast<int>(patcher.getError()));
		patcher.clearError();
	} else {
		LOG("picture offsets: watching for the Metal driver");
	}
}

// Looks for the card. Without one, Apple's drivers are left alone and nothing is offered to macOS.
static void look(void *, KernelPatcher &patcher) {
	const Card *mine {nullptr};
	IORegistryEntry *entry {nullptr};
	bool navi {false}, mixed {false};
	state.card = "there is no Radeon RX 6000";
	if (auto info = DeviceInfo::create()) {
		for (size_t i = 0; i < info->videoExternal.size(); i++) {
			auto &video = info->videoExternal[i];
			if (video.vendor != WIOKit::VendorID::ATIAMD) continue;
			// What the card says itself, and not what a startup file may claim.
			auto device = WIOKit::readPCIConfigValue(video.video, WIOKit::kIOPCIConfigDeviceID);
			if (device >= 0x7310 && device <= 0x736f) navi = true;   // RX 5000: macOS runs it, but for the board check
			auto board = device == 0x73ff ? WIOKit::readPCIConfigValue(video.video, WIOKit::kIOPCIConfigRevisionID) : 0;
			auto card = known(device, board);
			if (!card) continue;
			navi = true;
			if (!mine) {
				mine = card;
				entry = video.video;
				cardDevice = OSDynamicCast(IOService, video.video);
				choose(*card, device == 0x73ff ? board : WIOKit::readPCIConfigValue(video.video, WIOKit::kIOPCIConfigRevisionID));
			} else if (card != mine) {
				mixed = true;
			}
		}
		// The changes are for one kind of card, and another one could stop working with them.
		if (mixed) {
			mine = nullptr;
			state.chip = nullptr;
			state.card = "there are two different RX 6000 cards";
		}
		if (mine && !mine->apple) {
			entry->setProperty("HackbookRadeon", kOSBooleanTrue);
			if (auto nub = OSDynamicCast(IOService, entry)) nub->registerService();
		}
		DeviceInfo::deleter(info);
	}
	if (!navi && trial()) {
		// For a macOS without the card: makes the changes when `askForDrivers` has loaded Apple's drivers. Offers nothing.
		mine = known(trial());
		if (mine) {
			choose(*mine, 0);
			navi = true;
			LOG("trial for %x", state.device);
		}
	}
	bool needed[Kexts] {};
	needed[Library] = mine;
	needed[Graphics] = mine && state.chip->small;
	needed[Display] = mine && state.chip->parts;
	needed[Policy] = navi;
	for (size_t which = 0; which < Kexts; which++) {
		if (needed[which]) continue;
		kexts[which].switchOff();
		state.kexts[which] = "not needed";
	}
	LOG("card: %s %x", state.card, state.device);
	if (mine && state.chip->number == 24) stopOffsets(patcher);
	tell();
}

static const char *off[] {"-radeonoff"};
static const char *debug[] {"-radeondbg"};
static const char *beta[] {"-radeonbeta"};

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
	off, arrsize(off),
	debug, arrsize(debug),
	beta, arrsize(beta),
	KernelVersion::Sequoia,
	MacOS26,
	[]() {
		keepSaid();
		lilu.onPatcherLoadForce(look);
		lilu.onKextLoadForce(kexts, Kexts, loaded);
	}
};
