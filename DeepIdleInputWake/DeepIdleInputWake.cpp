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
//  Boot-args (all optional):
//    -diwoff         disable the kext          -diwnokbd   no keyboard wake
//    -diwnotp        no trackpad wake          -diwdbg     debug log      -diwbeta  newer macOS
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
	DCount
};

const char *diagNames[DCount] {
	"Routed", "Sleeps", "Wakes", "PicModes", "ApicFound",
	"KbdState", "KbdIrq", "KbdIrqSource", "KbdStatus", "KbdCmdBefore", "KbdCmdAfter", "KbdAck", "KbdErrors",
	"KbdIrqReopen", "KbdStatusAtWake",
	"TpState", "TpMode", "TpPin", "TpPinSource", "TpIrq", "TpIrqSource", "TpEnableRet", "TpDisableRet",
	"TpIrqReopen", "TpArmCount"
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
enum class TrackpadArmState { Idle, Armed, CleanupPending };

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

bool tpChecked {false}, tpReady {false};
TrackpadArmState tpArmState {TrackpadArmState::Idle};
uint32_t tpMode {TpModeNone}, tpPin {0}, tpIrq {0};
IOService *tpGpio {nullptr};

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
	OSObject *property = dev->copyProperty("IOInterruptSpecifiers");
	if (!property) return false;
	auto specs = OSDynamicCast(OSArray, property);
	auto spec = specs ? OSDynamicCast(OSData, specs->getObject(0)) : nullptr;
	bool found = false;
	if (spec) {
		// OSData does not require its backing bytes to be aligned for an integer load.
		if (const void *bytes = spec->getBytesNoCopy(0, sizeof(*irq))) {
			memcpy(irq, bytes, sizeof(*irq));
			found = true;
		} else if (const void *bytes16 = spec->getBytesNoCopy(0, sizeof(uint16_t))) {
			uint16_t line;
			memcpy(&line, bytes16, sizeof(line));
			*irq = line;
			found = true;
		}
	}
	property->release();
	return found;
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
	for (int i = 0; i < 2000; i++) {
		uint8_t status = inb(0x64);
		if (status == 0xFF) return false;
		if (status & 1) {
			uint8_t value = inb(0x60);
			// AUX, receive-timeout and parity-error bytes aren't keyboard replies.
			if (!(status & 0xE0)) { *v = value; return true; }
		}
		IODelay(10);
	}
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
	auto fail = [](uint32_t error) {
		put(DKbdErrors, error);
		return false;
	};
	uint8_t st = inb(0x64);
	put(DKbdStatus, st);
	put(DKbdAck, 0);
	if (st == 0xFF) return fail(0x80);                           // no 8042
	uint8_t cb = 0, ack = 0;
	flush();
	if (!waitIn()) return fail(1);
	outb(0x64, 0xAE);                                            // enable the keyboard interface
	if (!waitIn()) return fail(2);
	outb(0x64, 0x20);                                            // read the command byte
	if (!readOut(&cb)) return fail(4);                            // never write a guessed command byte
	put(DKbdCmdBefore, cb);
	uint8_t ncb = static_cast<uint8_t>((cb | 0x01) & ~0x10);     // keyboard IRQ on, keyboard clock on
	if (!waitIn()) return fail(8);
	outb(0x64, 0x60);
	if (!waitIn()) return fail(16);
	outb(0x60, ncb);
	put(DKbdCmdAfter, ncb);
	if (!waitIn()) return fail(32);
	outb(0x60, 0xF4);                                            // keyboard: enable scanning
	if (!readOut(&ack)) return fail(64);
	put(DKbdAck, ack);
	if (ack != 0xFA) return fail(64);
	flush();
	put(DKbdErrors, 0);
	return true;
}

// ---------------------------------------------------------------- trackpad (VoodooI2C)

TpMode readTrackpadMode(IOService *dev) {
	OSObject *property = dev->copyProperty("Interrupt Mode");
	if (!property) return TpModeNone;
	auto mode = OSDynamicCast(OSString, property);
	TpMode result = TpModeNone;
	if (mode && mode->isEqualTo("GPIO")) result = TpModeGpio;
	else if (mode && mode->isEqualTo("APIC")) result = TpModeApic;
	property->release();
	return result;
}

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
				if (readTrackpadMode(s) == TpModeNone) continue;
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
	if (!dev) return why;

	TpMode mode = readTrackpadMode(dev);
	uint32_t pin = 0, irq = 0;
	if (mode == TpModeGpio && !havePin) {
		OSObject *property = dev->copyProperty("gpioPin");
		auto gpioPin = OSDynamicCast(OSNumber, property);
		if (gpioPin) pin = gpioPin->unsigned32BitValue();
		else mode = TpModeNone;
		if (property) property->release();
	}
	if (mode == TpModeNone) {
		dev->release();
		return TpPolling;
	}
	if (mode == TpModeGpio) {
		if (havePin) pin = pinArg;
		put(DTpPinSource, havePin ? 1 : 2);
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
}

void trackpadArm() {
	if (!tpReady || tpArmState != TrackpadArmState::Idle) return;
	if (tpMode == TpModeGpio) {
		// VoodooGPIO only enables a pin that a driver registered, and knows its platform's registers.
		IOReturn r = tpGpio->enableInterrupt(static_cast<int>(tpPin));
		put(DTpEnableRet, static_cast<uint32_t>(r));
		if (r != kIOReturnSuccess) return;
	}
	tpArmState = TrackpadArmState::Armed;
	bump(DTpArmCount);
}

void trackpadDisarm() {
	if (tpArmState == TrackpadArmState::Idle) return;
	if (tpMode == TpModeGpio) {
		IOReturn result = tpGpio->disableInterrupt(static_cast<int>(tpPin));
		put(DTpDisableRet, static_cast<uint32_t>(result));
		if (result != kIOReturnSuccess) {
			tpArmState = TrackpadArmState::CleanupPending;
			return;
		}
	}
	tpArmState = TrackpadArmState::Idle;
}

// ---------------------------------------------------------------- routes

IOReturn wrapSleepPlatform(void *pe) {
	bump(DSleeps);
	if (routed) {
		findApic();
		if (apic && handleSleepWake) {
			checkKeyboard();
			checkTrackpad();
			kbdArmed = kbdReady && keyboardOn();
			if (tpArmState == TrackpadArmState::CleanupPending) trackpadDisarm();
			trackpadArm();
		}
	}
	IOReturn ret = orgSleepPlatform(pe);
	trackpadDisarm();                  // Covers aborted sleep and retries failed GPIO cleanup.
	kbdArmed = false;
	return ret;
}

void wrapPicSleepWake(void *pe, uint32_t mode) {
	if (mode == 0) {
		if (kbdArmed) put(DKbdStatusAtWake, inb(0x64));
		trackpadDisarm();              // before AppleAPIC reopens the lines with the driver asleep
	}
	orgPicSleepWake(pe, mode);
	if (mode < 32 && diag[DPicModes]) diag[DPicModes]->setValue(diag[DPicModes]->unsigned64BitValue() | (1ULL << mode));
	if (mode == 1 && apic && handleSleepWake) {
		if (kbdArmed) put(DKbdIrqReopen, static_cast<uint32_t>(reopenLine(kbdIrq)));
		if (tpArmState == TrackpadArmState::Armed) put(DTpIrqReopen, static_cast<uint32_t>(reopenLine(tpIrq)));
	} else if (mode == 0) {
		bump(DWakes);
	}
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
	auto dict = OSDictionary::withCapacity(DCount + 4);
	if (!dict) return;
	for (uint32_t i = 0; i < DCount; i++) {
		diag[i] = OSNumber::withNumber(0ULL, 64);
		if (diag[i]) dict->setObject(diagNames[i], diag[i]);
	}
	if (auto s = OSString::withCString(xStringify(MODULE_VERSION))) { dict->setObject("Version", s); s->release(); }
	if (auto s = OSString::withCString(kbdWake ? "on" : "off (-diwnokbd)")) { dict->setObject("KeyboardWake", s); s->release(); }
	if (auto s = OSString::withCString(tpWake ? "on" : "off (-diwnotp)")) { dict->setObject("TrackpadWake", s); s->release(); }
	IORegistryEntry::getRegistryRoot()->setProperty("DeepIdleInputWake", dict);
	dict->release();                   // the registry and diag[] keep the objects
}

void pluginStart() {
	kbdWake = !checkKernelArgument("-diwnokbd");
	tpWake = !checkKernelArgument("-diwnotp");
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
