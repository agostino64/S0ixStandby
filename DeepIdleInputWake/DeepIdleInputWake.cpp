//
//  DeepIdleInputWake.cpp
//  Lilu plugin: lets the internal PS/2 keyboard (VoodooPS2) and an I2C-HID trackpad (VoodooI2C)
//  wake macOS from Deep Idle (S0ix). Generic: the trackpad device, its GPIO pin and the interrupt
//  lines are found at runtime; any of them can be set by hand with boot-args.
//
//  Based on kern_g15_kbdwake.cpp by rodgod-rr (WhateverXe branch g15-deep-idle,
//  https://github.com/b00t0x/WhateverXe/issues/80), written for a Dell G15 5530 with its trackpad
//  pad hard-coded. Mechanism found there by disassembling AppleACPIPlatform:
//   - AppleACPIPlatformExpert::sleepPlatform -> picSleepWake(1) masks every IOAPIC line and in
//     Deep Idle only the SCI is reopened. A line is reopened with
//     AppleAPICInterruptController::callPlatformFunction("HandleSleepWake", false, 2, line).
//   - VoodooPS2 turns the keyboard off in the 8042 at sleep; VoodooI2CHID masks its GPIO pin.
//  What this kext does:
//   - sleepPlatform (all drivers already asleep): re-enable the keyboard in the 8042 and, for a
//     trackpad in GPIO mode, unmask its pin through VoodooGPIO (enableInterrupt).
//   - picSleepWake(1): after all lines are masked, reopen the keyboard and trackpad lines.
//   - picSleepWake(0): before AppleAPIC restores the lines, mask the pin again (disableInterrupt):
//     the trackpad driver is still asleep and its level interrupt would keep firing.
//  Differences from the G15 code: nothing machine-specific is hard-coded (the pin goes through
//  VoodooGPIO, which knows every platform it supports and only enables pins that a driver
//  registered), no reads of private AppleAPIC fields, no allocation on the sleep/wake path, the
//  pin is also masked when sleepPlatform returns (aborted sleep), and onKextLoad cannot panic.
//
//  One keystroke = full wake. On x86, IOPMrootDomain::powerChangeDone(SLEEP_STATE) picks DarkWake or
//  FullWake right after sleepKernel() returns, from the "Wake Type" the platform driver published
//  ("User" -> darkWakeExit -> FullWake, xnu-12377 IOPMrootDomain.cpp). An IRQ 1 / GPIO wake publishes
//  none, so macOS wakes dark, and the keystroke that could promote it is usually lost: VoodooPS2
//  flushes the 8042 and resets its ring buffer at wake (resetController, initKeyboard), and a tickle
//  that arrives before that evaluation is dropped when darkWakeExit still holds the previous full
//  wake's value (only counted as activity after an idle/software sleep, not a lid-close one). The
//  next key then promotes the dark wake normally. So:
//   - picSleepWake(0) (interrupts still off, IRQ 1 not serviced yet): if the 8042 holds a keyboard
//     byte, read it; a make code or E0/E1 prefix is a keystroke. Nothing else counts (ACK, BAT,
//     resend, errors, break codes, aux data), so RTC, maintenance, network or lid wakes are untouched.
//   - IOPlatformWakeAction (IOCPUSleepKernel -> IOPlatformActionsPostResume: same PM thread, after
//     sleepPlatform returned, before powerChangeDone reads "Wake Type"; scheduler and interrupts on):
//     for a keystroke wake from Deep Idle with the lid open (ACPI _LID of the PNP0C0D device) and no
//     Wake Type already set by the platform, publish Wake Type "User", as a Mac's platform driver does.
//     No synthetic HID event, no polling, nothing changes before or during the halt.
//   A trackpad click wakes dark too, and the waking click does not come out of VoodooI2CHID's resume
//   as user activity (tested: a second click is needed). VoodooGPIO can't tell whether its pin
//   fired (disableInterrupt clears the status), so at picSleepWake(0) the
//   trackpad's IOAPIC redirection entry is read instead: a level entry with Remote IRR set was
//   delivered during the halt and not serviced yet. The same wake action then reports it.
//   Light touches don't wake: in the I2C-HID SLEEP power state VoodooI2CHID puts it in at sleep, the
//   touchpad only raises its interrupt for a click; keeping it scanning would cost power in Deep Idle.
//
//  Boot-args (all optional):
//    -diwoff         disable the kext          -diwnokbd   no keyboard wake
//    -diwnotp        no trackpad wake          -diwdbg     debug log      -diwbeta  newer macOS
//    -diwnofullwake  keyboard/trackpad wakes stay dark wakes (previous behavior)
//    -diwnotpfullwake  trackpad wakes stay dark wakes (its IOAPIC line is not read)
//    -diwnolid       don't check _LID before reporting a user wake
//    diwkbdirq=N     keyboard IOAPIC line      (default: PS/2 ACPI device, else ISA IRQ 1)
//    diwtpdev=NAME   VoodooI2C device to use   (default: TPD0/TPAD/TPL0... or the only one)
//    diwtppin=N      trackpad GPIO pin, VoodooGPIO numbering = ioreg "gpioPin"
//                    (e.g. 3 = GPP_B3 on Tiger Lake-LP)
//    diwtpirq=N      trackpad IOAPIC line      (default: GPIO controller, or the device in APIC mode)
//  Registry (root): DeepIdleInputWake (counters), DeepIdleInputWakeKeyboard, DeepIdleInputWakeTrackpad
//    ioreg -l -w0 -d1 | grep -E '"DeepIdleInputWake[A-Za-z]*" = '
//
//  SPDX-License-Identifier: BSD-3-Clause
//

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSDictionary.h>

namespace {

// ---------------------------------------------------------------- diagnostics

enum Diag : uint32_t {
	DRouted,          // 1 = both AppleACPIPlatformExpert routes installed
	DSleeps,          // sleepPlatform calls
	DWakes,           // picSleepWake(0) calls
	DPicModes,        // bitmask of picSleepWake modes seen
	DApicFound,       // AppleAPICInterruptController found
	DKbdState,        // see KbdState
	DKbdIrq,          // IOAPIC line reopened for the keyboard
	DKbdIrqSource,    // 1 boot-arg diwkbdirq, 2 PS/2 ACPI device, 3 ISA default
	DKbdStatus,       // 8042 status (port 0x64) before re-enabling
	DKbdCmdBefore,    // 8042 command byte left by VoodooPS2
	DKbdCmdAfter,     // command byte written (keyboard IRQ and clock on)
	DKbdAck,          // keyboard reply to 0xF4 (0xFA = ACK)
	DKbdErrors,       // 8042 timeout bitmask, 0 = ok
	DKbdIrqReopen,    // HandleSleepWake(2, line) result, 0 = success
	DKbdStatusAtWake, // 8042 status at picSleepWake(0), bit 0 = key data waiting
	DTpState,         // see TpState
	DTpMode,          // 1 GPIO pin through VoodooGPIO, 2 APIC line
	DTpPin,           // GPIO pin (VoodooGPIO numbering)
	DTpPinSource,     // 1 boot-arg diwtppin, 2 VoodooI2C gpioPin
	DTpIrq,           // IOAPIC line reopened for the trackpad
	DTpIrqSource,     // 1 boot-arg diwtpirq, 2 ACPI (GPIO controller or I2C device)
	DTpEnableRet,     // VoodooGPIO enableInterrupt(pin) at sleep, 0 = success
	DTpDisableRet,    // VoodooGPIO disableInterrupt(pin) at wake, 0 = success
	DTpIrqReopen,     // HandleSleepWake(2, line) result, 0 = success
	DTpArmCount,      // sleeps with the trackpad armed
	DWakeAction,      // 1 = IOPlatformWakeAction requested (keyboard wake on, -diwnofullwake not set)
	DWakeActions,     // IOPlatformWakeAction calls (one per wake once XNU installed the action)
	DWakeActionEarly, // wake actions that ran before picSleepWake(0) restored the lines (should stay 0)
	DKbdWakeByte,     // what the 8042 held at picSleepWake(0), see KbdByte (the scancode itself is not kept)
	DKbdUserWakes,    // wakes identified as a keystroke (make code or E0/E1 prefix)
	DUserWakeResult,  // decision for the last keystroke wake, see UserWake
	DUserWakePublished, // wakes reported to IOPMrootDomain as Wake Type "User"
	DLidAtWake,       // lid at the last keystroke wake, see LidAtWake
	DTpLineMap,       // IOAPIC of the trackpad line, see TpLineMap
	DTpLineAtWake,    // what the trackpad line showed at picSleepWake(0), see TpLine
	DTpRteAtWake,     // IOAPIC redirection entry (low 32 bits) of the trackpad line at picSleepWake(0)
	DTpUserWakes,     // wakes identified as raised by the trackpad (pending level interrupt on its line)
	DUserWakeSource,  // last user wake: 1 keyboard, 2 trackpad, 3 both
	DCount
};

const char *diagNames[DCount] {
	"Routed", "Sleeps", "Wakes", "PicModes", "ApicFound",
	"KbdState", "KbdIrq", "KbdIrqSource", "KbdStatus", "KbdCmdBefore", "KbdCmdAfter", "KbdAck", "KbdErrors",
	"KbdIrqReopen", "KbdStatusAtWake",
	"TpState", "TpMode", "TpPin", "TpPinSource", "TpIrq", "TpIrqSource", "TpEnableRet", "TpDisableRet",
	"TpIrqReopen", "TpArmCount",
	"WakeAction", "WakeActions", "WakeActionEarly", "KbdWakeByte", "KbdUserWakes", "UserWakeResult",
	"UserWakePublished", "LidAtWake", "TpLineMap", "TpLineAtWake", "TpRteAtWake", "TpUserWakes",
	"UserWakeSource"
};

OSNumber *diag[DCount] {};

void put(Diag d, uint64_t v) { if (diag[d]) diag[d]->setValue(v); }
void bump(Diag d) { if (diag[d]) diag[d]->addValue(1); }

enum KbdState : uint32_t {
	KbdNotChecked = 0,
	KbdReady      = 1,
	KbdOff        = 2,  // -diwnokbd
	KbdNoPS2      = 3,  // VoodooPS2 (ApplePS2Controller) not loaded
	KbdBadIrq     = 4,  // diwkbdirq out of range
};

enum TpState : uint32_t {
	TpNotChecked   = 0,
	TpReady        = 1,
	TpOff          = 2,  // -diwnotp
	TpNoDevice     = 3,  // no VoodooI2C device with an interrupt (or diwtpdev not found)
	TpAmbiguous    = 4,  // several candidates: set diwtpdev=NAME
	TpPolling      = 5,  // the device runs in polling mode, nothing can wake
	TpNoGpioDriver = 6,  // GPIO mode but VoodooGPIO not loaded
	TpBadIrq       = 7,  // interrupt line not found or out of range: set diwtpirq=N
};

enum TpMode : uint32_t { TpModeNone = 0, TpModeGpio = 1, TpModeApic = 2 };

enum KbdByte : uint32_t {
	KbdByteNone    = 0,  // 8042 output buffer empty
	KbdByteMake    = 1,  // make code: a key went down -> keystroke
	KbdBytePrefix  = 2,  // 0xE0 / 0xE1 prefix of an extended key -> keystroke
	KbdByteBreak   = 3,  // break code (key released), not a keystroke
	KbdByteReply   = 4,  // keyboard/controller reply: ACK 0xFA, resend 0xFE, BAT 0xAA/0xFC/0xFD, echo 0xEE
	KbdByteError   = 5,  // 0x00 / 0xFF: error or overrun
	KbdByteAux     = 6,  // byte from the aux (PS/2 mouse) port: left for VoodooPS2
	KbdByteNotRead = 7,  // -diwnofullwake (or no wake action): byte left for VoodooPS2
};

enum UserWake : uint32_t {
	UwNone         = 0,  // no keystroke wake yet
	UwPublished    = 1,  // Wake Type "User" published: IOPMrootDomain goes straight to FullWake
	UwAlreadyUser  = 2,  // the platform had already published a user wake
	UwPlatformType = 3,  // the platform published another wake type: left as is
	UwLidClosed    = 4,  // _LID: lid closed -> left as a dark wake (a closed Mac ignores its keyboard)
	UwLidUnknown   = 5,  // _LID could not be evaluated -> left as a dark wake (see -diwnolid)
	UwNotDeepIdle  = 6,  // IOPMSystemSleepType was not Deep Idle (7)
	UwNoRootDomain = 7,
};

enum TpLineMap : uint32_t {
	TpLineMapNone    = 0,  // not tried (trackpad not ready, -diwnofullwake or -diwnotpfullwake)
	TpLineMapped     = 1,  // IOAPIC found in the MADT and mapped
	TpLineNoMadt     = 2,  // no ACPI "APIC" table
	TpLineNoIoapic   = 3,  // no IOAPIC covers the line
	TpLineMapFailed  = 4,
};

enum TpLine : uint32_t {
	TpLineNotRead    = 0,
	TpLinePending    = 1,  // level entry, Remote IRR set: delivered during the halt -> trackpad wake
	TpLineIdle       = 2,  // level entry, nothing pending
	TpLineEdge       = 3,  // edge-triggered entry: Remote IRR says nothing, not used
	TpLineOutOfRange = 4,  // the line is past this IOAPIC's last entry
};

enum LidAtWake : uint32_t {
	LidNotChecked = 0,
	LidOpen       = 1,
	LidClosed     = 2,
	LidNoDevice   = 3,   // no ACPI PNP0C0D device: no lid, reported as a user wake
	LidError      = 4,   // _LID failed
	LidCheckOff   = 5,   // -diwnolid
};

// ---------------------------------------------------------------- state

const char *acpiPath[] {"/System/Library/Extensions/AppleACPIPlatform.kext/Contents/MacOS/AppleACPIPlatform"};
KernelPatcher::KextInfo acpiPlatform {"com.apple.driver.AppleACPIPlatform", acpiPath, arrsize(acpiPath), {true}, {},
                                      KernelPatcher::KextInfo::Unloaded};

using SleepPlatformFn = IOReturn (*)(void *);
using PicSleepWakeFn = void (*)(void *, uint32_t);
SleepPlatformFn orgSleepPlatform {nullptr};
PicSleepWakeFn orgPicSleepWake {nullptr};

bool routed {false};
bool kbdWake {true}, tpWake {true};

IOService *apic {nullptr};
const OSSymbol *handleSleepWake {nullptr};

bool kbdChecked {false}, kbdReady {false}, kbdArmed {false};
uint32_t kbdIrq {0};

bool tpChecked {false}, tpReady {false}, tpArmed {false};
uint32_t tpMode {TpModeNone}, tpPin {0}, tpIrq {0};
IOService *tpGpio {nullptr};

// Keystroke wake -> user wake. kbdUserWake is written in picSleepWake(0) and read by the wake action:
// both run on the PM thread (IOCPUSleepKernel -> haltCPU -> sleepPlatform, then
// IOPlatformActionsPostResume), one after the other, so no lock is needed.
bool fullWake {true}, lidCheck {true}, tpFullWake {true};
bool wakeActionReady {false};      // the service asked XNU for the wake action
bool kbdUserWake {false}, tpUserWake {false};
// IOAPIC that holds the trackpad line (from the MADT), mapped at the first sleep, read only in
// picSleepWake(0).
IOMemoryMap *ioapicMap {nullptr};
volatile uint32_t *ioapic {nullptr};
uint32_t ioapicGsiBase {0};
uint32_t sleepSeq {0}, picSleepSeq {0}, picWakeSeq {0};
bool lidChecked {false};
IOACPIPlatformDevice *lidDev {nullptr};
const OSSymbol *wakeTypeKey {nullptr};
OSString *wakeTypeUser {nullptr};

// Wake queue order: XNU runs higher IOPlatformWakeAction numbers first (IOPlatformActions.cpp stores
// them negated), so this runs after S0ixStandby (0x8000), i.e. after its LPS0 _DSM exit woke the EC.
constexpr uint32_t WakeActionPriority = 0x100;
// IOPMrootDomain.cpp: #define kIOPMRootDomainWakeTypeUser "User" (no public header). On x86,
// powerChangeDone(SLEEP_STATE) turns it into darkWakeExit = true, fullWakeReason = LocalUser.
constexpr const char *WakeTypeUser = "User";
// IOPMPrivate.h: kIOPMSystemSleepTypeKey, kIOPMSleepTypeDeepIdle (not in MacKernelSDK).
constexpr const char *SleepTypeKey = "IOPMSystemSleepType";
constexpr uint32_t SleepTypeDeepIdle = 7;

constexpr uint32_t MaxIrq = 240;   // IOAPIC lines; real platforms have 24..120

const char *trackpadNames[] {"TPD0", "TPD1", "TPD2", "TPAD", "TPL0", "TPL1", "TPL2", "ETPD", "SYNA", "ELAN"};

// ---------------------------------------------------------------- helpers

IOService *firstService(OSDictionary *m) {
	IOService *s = nullptr;
	if (!m) return nullptr;
	if (OSIterator *it = IOService::getMatchingServices(m)) {
		if ((s = OSDynamicCast(IOService, it->getNextObject()))) s->retain();
		it->release();
	}
	m->release();
	return s;
}

// First line of an ACPI device's IOInterruptSpecifiers.
bool firstIrq(IOService *dev, uint32_t *irq) {
	if (!dev) return false;
	auto specs = OSDynamicCast(OSArray, dev->getProperty("IOInterruptSpecifiers"));
	auto spec = specs ? OSDynamicCast(OSData, specs->getObject(0)) : nullptr;
	if (!spec) return false;
	if (spec->getLength() >= sizeof(uint32_t)) *irq = *static_cast<const uint32_t *>(spec->getBytesNoCopy());
	else if (spec->getLength() >= sizeof(uint16_t)) *irq = *static_cast<const uint16_t *>(spec->getBytesNoCopy());
	else return false;
	return true;
}

// Interrupt line of the ACPI device with this name (the I2C device of a trackpad in APIC mode).
bool acpiIrqByName(const char *name, uint32_t *irq) {
	if (!name) return false;
	uint32_t found = 0, value = 0;
	if (OSDictionary *m = IOService::nameMatching(name)) {
		if (OSIterator *it = IOService::getMatchingServices(m)) {
			while (OSObject *o = it->getNextObject()) {
				auto s = OSDynamicCast(IOService, o);
				uint32_t v = 0;
				if (s && s->metaCast("IOACPIPlatformDevice") && firstIrq(s, &v)) { value = v; found++; }
			}
			it->release();
		}
		m->release();
	}
	if (found != 1) return false;
	*irq = value;
	return true;
}

IOReturn reopenLine(uint32_t line) {
	return apic->callPlatformFunction(handleSleepWake, false, reinterpret_cast<void *>(2),
	                                  reinterpret_cast<void *>(static_cast<uintptr_t>(line)), nullptr, nullptr);
}

void findApic() {
	if (apic) return;
	apic = firstService(IOService::serviceMatching("AppleAPICInterruptController"));
	put(DApicFound, apic != nullptr);
}

// ---------------------------------------------------------------- 8042 keyboard

inline uint8_t inb(uint16_t p) { uint8_t v; asm volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
inline void outb(uint16_t p, uint8_t v) { asm volatile("outb %0, %1" : : "a"(v), "Nd"(p)); }

bool waitIn() {                    // input buffer empty: the controller accepts a byte
	for (int i = 0; i < 2000; i++) { if (!(inb(0x64) & 2)) return true; IODelay(10); }
	return false;
}

bool readOut(uint8_t *v) {         // a byte is waiting in the output buffer
	for (int i = 0; i < 2000; i++) { if (inb(0x64) & 1) { *v = inb(0x60); return true; } IODelay(10); }
	return false;
}

void flush() { for (int i = 0; i < 32 && (inb(0x64) & 1); i++) { (void)inb(0x60); IODelay(10); } }

void checkKeyboard() {
	if (kbdChecked) return;
	kbdChecked = true;
	if (!kbdWake) { put(DKbdState, KbdOff); return; }

	IOService *ps2 = firstService(IOService::serviceMatching("ApplePS2Controller"));
	if (!ps2) {
		put(DKbdState, KbdNoPS2);
		IORegistryEntry::getRegistryRoot()->setProperty("DeepIdleInputWakeKeyboard", "off: VoodooPS2 not loaded");
		return;
	}
	uint32_t irq = 0, source = 0;
	if (lilu_get_boot_args("diwkbdirq", &irq, sizeof(irq))) source = 1;
	else if (firstIrq(ps2->getProvider(), &irq)) source = 2;
	else { irq = 1; source = 3; }
	ps2->release();

	put(DKbdIrq, irq);
	put(DKbdIrqSource, source);
	char buf[96];
	if (irq == 0 || irq >= MaxIrq) {
		put(DKbdState, KbdBadIrq);
		snprintf(buf, sizeof(buf), "off: bad IRQ %u", irq);
	} else {
		kbdIrq = irq;
		kbdReady = true;
		put(DKbdState, KbdReady);
		snprintf(buf, sizeof(buf), "PS/2, IRQ %u (%s)", irq, source == 1 ? "diwkbdirq" : source == 2 ? "ACPI" : "ISA default");
	}
	IORegistryEntry::getRegistryRoot()->setProperty("DeepIdleInputWakeKeyboard", buf);
}

bool keyboardOn() {
	uint8_t st = inb(0x64);
	put(DKbdStatus, st);
	if (st == 0xFF) { put(DKbdErrors, 0x80); return false; }   // no 8042
	uint32_t err = 0;
	uint8_t cb = 0, ack = 0;
	flush();
	if (!waitIn()) err |= 1;
	outb(0x64, 0xAE);                                            // enable the keyboard interface
	if (!waitIn()) err |= 2;
	outb(0x64, 0x20);                                            // read the command byte
	if (!readOut(&cb)) {
		put(DKbdErrors, err | 4);
		return false;                                            // never write a guessed command byte
	}
	put(DKbdCmdBefore, cb);
	uint8_t ncb = static_cast<uint8_t>((cb | 0x01) & ~0x10);     // keyboard IRQ on, keyboard clock on
	if (!waitIn()) err |= 8;
	outb(0x64, 0x60);
	if (!waitIn()) err |= 16;
	outb(0x60, ncb);
	put(DKbdCmdAfter, ncb);
	if (!waitIn()) err |= 32;
	outb(0x60, 0xF4);                                            // keyboard: enable scanning
	if (!readOut(&ack)) err |= 64;
	put(DKbdAck, ack);
	flush();
	put(DKbdErrors, err);
	return true;
}

uint32_t classifyKbdByte(uint8_t b) {
	if (b == 0xE0 || b == 0xE1) return KbdBytePrefix;
	if (b == 0x00 || b == 0xFF) return KbdByteError;
	if (b == 0xFA || b == 0xFE || b == 0xAA || b == 0xEE || b == 0xFC || b == 0xFD) return KbdByteReply;
	return (b & 0x80) ? KbdByteBreak : KbdByteMake;
}

// picSleepWake(0): interrupts off, IRQ 1 not serviced yet, so a keyboard byte still in the 8042 ended the
// halt or arrived during it. It is read here only to classify it: VoodooPS2 discards it at wake anyway
// (resetController -> flushDataPort, initKeyboard resets its ring buffer), and like on a Mac the key that
// wakes the machine is not typed. Port I/O and plain stores only.
uint32_t readWakeByte(uint8_t status) {
	if (!(status & 0x01)) return KbdByteNone;
	if (status & 0x20) return KbdByteAux;
	if (!fullWake || !wakeActionReady) return KbdByteNotRead;
	uint32_t cls = classifyKbdByte(inb(0x60));
	if (cls == KbdByteMake || cls == KbdBytePrefix) kbdUserWake = true;
	return cls;
}

// ---------------------------------------------------------------- trackpad (VoodooI2C)

// Picks the VoodooI2C device: diwtpdev=NAME, else a usual trackpad name, else the only device
// that has an interrupt. Returns it retained, or nullptr with *why set.
IOService *findTrackpadDevice(uint32_t *why) {
	char want[16] {};
	bool byName = lilu_get_boot_args("diwtpdev", want, sizeof(want) - 1) && want[0];
	IOService *chosen = nullptr, *preferred = nullptr, *first = nullptr;
	uint32_t candidates = 0;
	if (OSDictionary *m = IOService::serviceMatching("VoodooI2CDeviceNub")) {
		if (OSIterator *it = IOService::getMatchingServices(m)) {
			while (OSObject *o = it->getNextObject()) {
				auto s = OSDynamicCast(IOService, o);
				if (!s) continue;
				const char *name = s->getName();
				if (byName) {
					if (name && !strncmp(name, want, sizeof(want))) { chosen = s; break; }
					continue;
				}
				auto mode = OSDynamicCast(OSString, s->getProperty("Interrupt Mode"));
				if (!mode || !(mode->isEqualTo("GPIO") || mode->isEqualTo("APIC"))) continue;
				candidates++;
				if (!first) first = s;
				if (!preferred && name)
					for (auto p : trackpadNames)
						if (!strcmp(name, p)) { preferred = s; break; }
			}
			if (!byName) chosen = preferred ? preferred : (candidates == 1 ? first : nullptr);
			if (chosen) chosen->retain();
			it->release();
		}
		m->release();
	}
	if (!chosen) *why = (!byName && candidates > 1) ? TpAmbiguous : TpNoDevice;
	return chosen;
}

uint32_t resolveTrackpad() {
	if (!tpWake) return TpOff;

	uint32_t pinArg = 0, irqArg = 0, why = TpNoDevice;
	bool havePin = lilu_get_boot_args("diwtppin", &pinArg, sizeof(pinArg));
	bool haveIrq = lilu_get_boot_args("diwtpirq", &irqArg, sizeof(irqArg));

	IOService *dev = findTrackpadDevice(&why);
	if (!dev && !havePin) return why;

	uint32_t mode = TpModeNone, pin = 0, irq = 0;
	if (havePin) {
		mode = TpModeGpio;
		pin = pinArg;
		put(DTpPinSource, 1);
	} else {
		auto m = OSDynamicCast(OSString, dev->getProperty("Interrupt Mode"));
		auto n = OSDynamicCast(OSNumber, dev->getProperty("gpioPin"));
		if (m && m->isEqualTo("GPIO") && n) {
			mode = TpModeGpio;
			pin = n->unsigned32BitValue();
			put(DTpPinSource, 2);
		} else if (m && m->isEqualTo("APIC")) {
			mode = TpModeApic;
		} else {
			dev->release();
			return TpPolling;
		}
	}
	put(DTpMode, mode);

	char name[16] {};
	if (dev) {
		const char *devName = dev->getName();
		if (devName) strlcpy(name, devName, sizeof(name));
	}

	IOService *gpio = nullptr;
	if (mode == TpModeGpio) {
		put(DTpPin, pin);
		gpio = firstService(IOService::serviceMatching("VoodooGPIO"));
		if (!gpio) { if (dev) dev->release(); return TpNoGpioDriver; }
	}

	if (haveIrq) { irq = irqArg; put(DTpIrqSource, 1); }
	else if (mode == TpModeGpio ? firstIrq(gpio->getProvider(), &irq) : acpiIrqByName(name, &irq)) put(DTpIrqSource, 2);
	else { if (gpio) gpio->release(); if (dev) dev->release(); return TpBadIrq; }
	put(DTpIrq, irq);
	if (irq == 0 || irq >= MaxIrq) { if (gpio) gpio->release(); if (dev) dev->release(); return TpBadIrq; }

	char buf[128];
	if (mode == TpModeGpio)
		snprintf(buf, sizeof(buf), "%s, GPIO pin %u (%s) on %s, IRQ %u (%s)", name[0] ? name : "?", pin,
		         havePin ? "diwtppin" : "VoodooI2C", gpio->getProvider() ? gpio->getProvider()->getName() : "?",
		         irq, haveIrq ? "diwtpirq" : "ACPI");
	else
		snprintf(buf, sizeof(buf), "%s, APIC, IRQ %u (%s)", name, irq, haveIrq ? "diwtpirq" : "ACPI");
	IORegistryEntry::getRegistryRoot()->setProperty("DeepIdleInputWakeTrackpad", buf);

	if (dev) dev->release();
	tpGpio = gpio;                     // kept for the lifetime of the kext
	tpMode = mode;
	tpPin = pin;
	tpIrq = irq;
	return TpReady;
}

// ---------------------------------------------------------------- trackpad wake identification

// VoodooGPIO has no way to tell whether the trackpad pin fired (disableInterrupt clears the status),
// so the trackpad's IOAPIC line is looked at instead. Its redirection entry is level-triggered
// (GPIO controller, or I2C-HID in APIC mode); Remote IRR is set when the local APIC accepted the
// interrupt and stays set until the EOI. At picSleepWake(0) nothing has been serviced since the halt,
// so Remote IRR = 1 means the line was raised during it. The trackpad pin is the only one DIW arms.
// The IOAPIC (Intel 82093AA / IOxAPIC register model: IOREGSEL at 0x00, IOWIN at 0x10, version at
// index 1, entry n at 0x10 + 2n) is located through the MADT (ACPI "APIC", type 1 entries).

uint32_t le32(const uint8_t *p) {
	return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 |
	       static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24;
}

// Thread context (first sleep). The table is not retained by getACPITableData; it is read here only.
uint32_t mapTrackpadIoapic() {
	const OSData *madt = nullptr;
	if (IOService *dev = firstService(IOService::serviceMatching("IOACPIPlatformDevice"))) {
		if (auto acpi = OSDynamicCast(IOACPIPlatformDevice, dev)) madt = acpi->getACPITableData("APIC", 0);
		dev->release();
	}
	if (!madt)
		if (IOService *pe = IOService::getPlatform())
			if (auto tables = OSDynamicCast(OSDictionary, pe->getProperty("ACPI Tables")))
				madt = OSDynamicCast(OSData, tables->getObject("APIC"));
	if (!madt || madt->getLength() < 44) return TpLineNoMadt;

	auto p = static_cast<const uint8_t *>(madt->getBytesNoCopy());
	uint32_t len = le32(p + 4);
	if (len > madt->getLength()) len = madt->getLength();
	uint32_t addr = 0, base = 0;
	bool found = false;
	for (uint32_t off = 44; off + 2 <= len;) {               // 36-byte header, LAPIC address, flags
		uint8_t type = p[off], size = p[off + 1];
		if (size < 2 || off + size > len) break;
		if (type == 1 && size >= 12) {                       // I/O APIC: id, reserved, address, GSI base
			uint32_t gsi = le32(p + off + 8);
			if (gsi <= tpIrq && (!found || gsi > base)) { addr = le32(p + off + 4); base = gsi; found = true; }
		}
		off += size;
	}
	if (!found || !addr) return TpLineNoIoapic;

	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(addr, 0x20, kIODirectionInOut);
	if (md) {
		ioapicMap = md->map(kIOMapInhibitCache);
		md->release();
	}
	if (!ioapicMap) return TpLineMapFailed;
	ioapicGsiBase = base;
	ioapic = reinterpret_cast<volatile uint32_t *>(ioapicMap->getVirtualAddress());
	return TpLineMapped;
}

// picSleepWake(0): the other CPUs are halted and interrupts are off, so nothing else uses
// IOREGSEL/IOWIN now; IOREGSEL is put back. MMIO reads and plain stores only.
uint32_t readTrackpadLine() {
	volatile uint32_t *sel = ioapic, *win = ioapic + 4;
	uint32_t saved = *sel;
	*sel = 0x01;
	uint32_t maxEntry = (*win >> 16) & 0xFF;
	uint32_t index = tpIrq - ioapicGsiBase;
	uint32_t rte = 0;
	if (index <= maxEntry) {
		*sel = 0x10 + 2 * index;
		rte = *win;
	}
	*sel = saved & 0xFF;
	if (index > maxEntry) return TpLineOutOfRange;
	put(DTpRteAtWake, rte);
	if (!(rte & (1u << 15))) return TpLineEdge;               // trigger mode 0 = edge
	if (!(rte & (1u << 14))) return TpLineIdle;               // Remote IRR
	tpUserWake = true;
	return TpLinePending;
}

void checkTrackpad() {
	if (tpChecked) return;
	tpChecked = true;
	uint32_t st = resolveTrackpad();
	tpReady = st == TpReady;
	put(DTpState, st);
	if (!tpReady) {
		char buf[64];
		snprintf(buf, sizeof(buf), "off: state %u", st);
		IORegistryEntry::getRegistryRoot()->setProperty("DeepIdleInputWakeTrackpad", buf);
	}
	SYSLOG("diw", "trackpad wake state %u, mode %u, pin %u, IRQ %u", st, tpMode, tpPin, tpIrq);
	if (tpReady && fullWake && tpFullWake && wakeActionReady) put(DTpLineMap, mapTrackpadIoapic());
}

void trackpadArm() {
	if (!tpReady || tpArmed) return;
	if (tpMode == TpModeGpio) {
		// VoodooGPIO only enables a pin that a driver registered, and knows its platform's registers.
		IOReturn r = tpGpio->enableInterrupt(static_cast<int>(tpPin));
		put(DTpEnableRet, static_cast<uint32_t>(r));
		if (r != kIOReturnSuccess) return;
	}
	tpArmed = true;
	bump(DTpArmCount);
}

void trackpadDisarm() {
	if (!tpArmed) return;
	tpArmed = false;
	if (tpMode == TpModeGpio)
		put(DTpDisableRet, static_cast<uint32_t>(tpGpio->disableInterrupt(static_cast<int>(tpPin))));
}

// ---------------------------------------------------------------- routes

IOReturn wrapSleepPlatform(void *pe) {
	bump(DSleeps);
	sleepSeq++;
	kbdUserWake = tpUserWake = false;
	if (routed) {
		findApic();
		if (apic && handleSleepWake) {
			checkKeyboard();
			checkTrackpad();
			kbdArmed = kbdReady && keyboardOn();
			trackpadArm();
		}
	}
	IOReturn ret = orgSleepPlatform(pe);
	trackpadDisarm();                  // no-op after a normal wake; covers an aborted sleep
	kbdArmed = false;
	return ret;
}

void wrapPicSleepWake(void *pe, uint32_t mode) {
	if (mode == 0) {
		picWakeSeq = sleepSeq;
		if (kbdArmed) {
			uint8_t st = inb(0x64);
			put(DKbdStatusAtWake, st);
			put(DKbdWakeByte, readWakeByte(st));
		}
		if (tpArmed && ioapic && fullWake && tpFullWake && wakeActionReady)
			put(DTpLineAtWake, readTrackpadLine());   // before the pin is masked and AppleAPIC touches the line
		trackpadDisarm();              // before AppleAPIC reopens the lines with the driver asleep
	} else if (mode == 1) {
		picSleepSeq = sleepSeq;
	}
	orgPicSleepWake(pe, mode);
	if (mode < 32 && diag[DPicModes]) diag[DPicModes]->setValue(diag[DPicModes]->unsigned64BitValue() | (1ULL << mode));
	if (mode == 1 && apic && handleSleepWake) {
		if (kbdArmed) put(DKbdIrqReopen, static_cast<uint32_t>(reopenLine(kbdIrq)));
		if (tpArmed) put(DTpIrqReopen, static_cast<uint32_t>(reopenLine(tpIrq)));
	} else if (mode == 0) {
		bump(DWakes);
	}
}

// ---------------------------------------------------------------- keystroke wake -> user wake

// The ACPI lid (PNP0C0D) as AppleACPIPlatform publishes it. Looked up at the first keystroke wake,
// from the wake action (thread context), and kept.
void findLid() {
	if (lidChecked) return;
	lidChecked = true;
	if (OSDictionary *m = IOService::nameMatching("PNP0C0D")) {
		if (OSIterator *it = IOService::getMatchingServices(m)) {
			while (OSObject *o = it->getNextObject())
				if ((lidDev = OSDynamicCast(IOACPIPlatformDevice, o))) { lidDev->retain(); break; }
			it->release();
		}
		m->release();
	}
}

// The lid as the firmware sees it now. IOPMrootDomain's clamshell state is not used: it still says
// "closed" when the lid was opened during the halt and its notification is not processed yet.
uint32_t lidAtWake() {
	if (!lidCheck) return LidCheckOff;
	findLid();
	if (!lidDev) return LidNoDevice;
	UInt32 v = 0;
	if (lidDev->evaluateInteger("_LID", &v) != kIOReturnSuccess) return LidError;
	return v ? LidOpen : LidClosed;
}

uint32_t reportUserWake() {
	IOPMrootDomain *root = IOService::getPMRootDomain();
	if (!root || !wakeTypeKey || !wakeTypeUser) return UwNoRootDomain;

	OSObject *obj = root->copyProperty(SleepTypeKey);
	auto type = OSDynamicCast(OSNumber, obj);
	bool deepIdle = type && type->unsigned32BitValue() == SleepTypeDeepIdle;
	OSSafeReleaseNULL(obj);
	if (!deepIdle) return UwNotDeepIdle;

	uint32_t lid = lidAtWake();
	put(DLidAtWake, lid);
	if (lid == LidClosed) return UwLidClosed;
	if (lid == LidError) return UwLidUnknown;

	// Same rule as IOPMrootDomain for its own wake types: never replace one the platform published.
	obj = root->copyProperty(kIOPMRootDomainWakeTypeKey);   // IOPMrootDomain overrides only the const char * one
	auto cur = OSDynamicCast(OSString, obj);
	uint32_t ret;
	if (cur && cur->getLength()) {
		ret = cur->isEqualTo(wakeTypeUser) ? UwAlreadyUser : UwPlatformType;
	} else {
		root->setProperty(wakeTypeKey, wakeTypeUser);
		bump(DUserWakePublished);
		ret = UwPublished;
	}
	OSSafeReleaseNULL(obj);
	return ret;
}

// IOPlatformWakeAction. Every wake: two comparisons unless the keyboard or the trackpad raised it.
void onPlatformWake() {
	bump(DWakeActions);
	if (picSleepSeq == sleepSeq && picWakeSeq != sleepSeq) bump(DWakeActionEarly);
	uint32_t source = (kbdUserWake ? 1 : 0) | (tpUserWake ? 2 : 0);
	kbdUserWake = tpUserWake = false;
	if (!source) return;
	if (source & 1) bump(DKbdUserWakes);
	if (source & 2) bump(DTpUserWakes);
	put(DUserWakeSource, source);
	uint32_t ret = reportUserWake();
	put(DUserWakeResult, ret);
	DBGLOG("diw", "user wake (source %u): result %u, lid %u", source, ret,
	       diag[DLidAtWake] ? diag[DLidAtWake]->unsigned32BitValue() : 0);
}

void processKext(void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
	if (index != acpiPlatform.loadIndex) return;
	handleSleepWake = OSSymbol::withCStringNoCopy("HandleSleepWake");
	KernelPatcher::RouteRequest routes[] {
		{"__ZN23AppleACPIPlatformExpert13sleepPlatformEv", wrapSleepPlatform, orgSleepPlatform},
		{"__ZN23AppleACPIPlatformExpert12picSleepWakeEj", wrapPicSleepWake, orgPicSleepWake},
	};
	bool ok = patcher.routeMultiple(index, routes, address, size);
	if (!ok) patcher.clearError();
	routed = ok && orgSleepPlatform && orgPicSleepWake;
	put(DRouted, routed);
	SYSLOG("diw", "AppleACPIPlatformExpert routes %s", routed ? "installed" : "failed, nothing will be changed");
}

void publishDiagnostics() {
	auto dict = OSDictionary::withCapacity(DCount + 6);
	if (!dict) return;
	for (uint32_t i = 0; i < DCount; i++) {
		diag[i] = OSNumber::withNumber(0ULL, 64);
		if (diag[i]) dict->setObject(diagNames[i], diag[i]);
	}
	if (auto s = OSString::withCString(xStringify(MODULE_VERSION))) { dict->setObject("Version", s); s->release(); }
	if (auto s = OSString::withCString(kbdWake ? "on" : "off (-diwnokbd)")) { dict->setObject("KeyboardWake", s); s->release(); }
	if (auto s = OSString::withCString(tpWake ? "on" : "off (-diwnotp)")) { dict->setObject("TrackpadWake", s); s->release(); }
	if (auto s = OSString::withCString(fullWake ? "on" : "off (-diwnofullwake)")) { dict->setObject("KeyboardFullWake", s); s->release(); }
	if (auto s = OSString::withCString(lidCheck ? "on" : "off (-diwnolid)")) { dict->setObject("LidCheck", s); s->release(); }
	if (auto s = OSString::withCString(!fullWake ? "off (-diwnofullwake)" : tpFullWake ? "on" : "off (-diwnotpfullwake)")) {
		dict->setObject("TrackpadFullWake", s);
		s->release();
	}
	IORegistryEntry::getRegistryRoot()->setProperty("DeepIdleInputWake", dict);
	dict->release();                   // the registry and diag[] keep the objects
}

void pluginStart() {
	kbdWake = !checkKernelArgument("-diwnokbd");
	tpWake = !checkKernelArgument("-diwnotp");
	fullWake = !checkKernelArgument("-diwnofullwake");
	lidCheck = !checkKernelArgument("-diwnolid");
	tpFullWake = !checkKernelArgument("-diwnotpfullwake");
	wakeTypeKey = OSSymbol::withCStringNoCopy(kIOPMRootDomainWakeTypeKey);
	wakeTypeUser = OSString::withCStringNoCopy(WakeTypeUser);
	publishDiagnostics();
	// Not onKextLoadForce: if Lilu refuses, log it and stay inactive instead of panicking at boot.
	auto err = lilu.onKextLoad(&acpiPlatform, 1, processKext, nullptr);
	if (err != LiluAPI::Error::NoError)
		SYSLOG("diw", "onKextLoad failed %d, nothing will be changed", static_cast<int>(err));
}

const char *bootargOff[] {"-diwoff"};
const char *bootargDebug[] {"-diwdbg"};
const char *bootargBeta[] {"-diwbeta"};

} // namespace

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal,
	bootargOff,
	arrsize(bootargOff),
	bootargDebug,
	arrsize(bootargDebug),
	bootargBeta,
	arrsize(bootargBeta),
	KernelVersion::BigSur,
	KernelVersion::Tahoe,
	pluginStart
};

// IOService of the "DeepIdleInputWakeAction" personality (IOResources), next to Lilu's own service
// (plugin_start.cpp), which has no way to receive platform actions. Only instantiated when Lilu
// started the plugin and a keyboard or trackpad wake can be reported.
class EXPORT DeepIdleInputWakeAction : public IOService {
	OSDeclareDefaultStructors(DeepIdleInputWakeAction)
public:
	IOService *probe(IOService *provider, SInt32 *score) override;
	bool start(IOService *provider) override;
	using IOService::callPlatformFunction;
	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
	                              void *param1, void *param2, void *param3, void *param4) override;
};

OSDefineMetaClassAndStructors(DeepIdleInputWakeAction, IOService)

IOService *DeepIdleInputWakeAction::probe(IOService *provider, SInt32 *score) {
	if (!ADDPR(startSuccess) || !fullWake || !(kbdWake || (tpWake && tpFullWake))) return nullptr;
	return IOService::probe(provider, score);
}

bool DeepIdleInputWakeAction::start(IOService *provider) {
	if (!IOService::start(provider)) return false;
	// XNU installs the action once start() returns true (IOService::startCandidate ->
	// IOInstallServiceSleepPlatformActions).
	setProperty("IOPlatformWakeAction", static_cast<unsigned long long>(WakeActionPriority), 32);
	wakeActionReady = true;
	put(DWakeAction, 1);
	return true;
}

IOReturn DeepIdleInputWakeAction::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                                       void *param1, void *param2, void *param3, void *param4) {
	if (functionName && functionName->isEqualTo("IOPlatformWakeAction")) {
		onPlatformWake();
		return kIOReturnSuccess;
	}
	return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// Kext lifecycle as Xcode generates it: libkmod's _start/_stop forward to _realmain/_antimain.
#ifndef KEXT_BUNDLE_ID
#define KEXT_BUNDLE_ID com.agostino64.DeepIdleInputWake
#endif
extern "C" {
extern kern_return_t _start(kmod_info_t *, void *);
extern kern_return_t _stop(kmod_info_t *, void *);
extern kern_return_t DeepIdleInputWake_kern_start(kmod_info_t *, void *);
extern kern_return_t DeepIdleInputWake_kern_stop(kmod_info_t *, void *);
// One more macro level so KEXT_BUNDLE_ID expands before KMOD_EXPLICIT_DECL stringizes it.
#define DIW_KMOD_DECL(id, version) KMOD_EXPLICIT_DECL(id, version, _start, _stop)
__attribute__((visibility("default"))) DIW_KMOD_DECL(KEXT_BUNDLE_ID, xStringify(MODULE_VERSION))
__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = DeepIdleInputWake_kern_start;
__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = DeepIdleInputWake_kern_stop;
__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;
}
