//
//  S0ixStandby.cpp
//  S0ixStandby — Modern Standby (S0ix) support for macOS "Deep Idle" sleep.
//
//  How it fits together (see docs/RESEARCH-2A.md):
//    * An SSDT (acpi/SSDT-DEEPIDLE) makes AppleACPIPlatform publish
//      IOPMDeepIdleSupported; macOS then sleeps with IOPMSystemSleepType 7
//      ("Deep Idle", XNU acpi_idle_kernel()) instead of ACPI S3.
//    * Apple never calls the LPS0 _DSM that PC firmware expects for Modern
//      Standby. This kext calls it from IOPlatformSleepAction (after all
//      drivers slept, before the CPUs halt, thread context, interrupts on) and
//      IOPlatformWakeAction, but only for Deep Idle sleeps.
//    * It also reads the SLP_S0 residency counter described by ACPI LPIT, so
//      every sleep reports how long the platform really spent in S0ix.
//
//  _DSM GUIDs and function numbers follow the Intel/Microsoft/AMD LPS0
//  specifications (Linux drivers/acpi/x86/s2idle.c used only as a cross-check).
//
//  Boot-args:  -s0ixoff    do not load
//              -s0ixnodsm  meter only, never call _DSM
//              -s0ixdbg    verbose logging
//              -s0ixd3     keep driverless PCI endpoints in D3hot (from 60 s after
//                          boot, re-applied before each Deep Idle)
//              -s0ixpmcdump snapshot the PMC register page (with the SLP_S0
//                          counter) at boot and at each Deep Idle halt
//              (default)   Intel Gen11/12 iGPU: full GT reset at a Deep Idle wake,
//                          before drivers, when the GPU kept its state (S0ixGPU.cpp);
//                          skipped when WhateverXe reports TGLS0SleepHookRouted
//              -s0ixnogpureset  never reset the GPU
//              -s0ixgpureset    reset even when WhateverXe keeps the retained GT
//              -s0ixwifipm let IOPCIFamily put the Wi-Fi PCI function in D3 for
//                          sleep (enablePCIPowerManagement), with _PS3 and config
//                          restore on wake (experimental)
//              -s0ixsatapm the same for the Intel AHCI (SATA) controller: D3 for
//                          sleep through IOPCIFamily (experimental). Without it
//                          the controller is only observed: PMCSR and port link
//                          state (PxSSTS.IPM, PxDEVSLP) at sleep and wake
//              -s0ixhdapm  restore Intel cAVS/HDA (00:1f.3) PCI CGCTL (0x48)
//                          clock-gating bits (0x00FB09FF) and PGCTL (0x44) across
//                          Deep Idle, restoring saved values on wake (s0ixhdacg=N
//                          and s0ixhdapg=N override CGCTL/PGCTL)
//              -s0ixishpm  boot Intel ISH (00:12.0) once while awake and send
//                          ISHTP suspend (D0i3) / resume across Deep Idle (#7)
//              -s0ixpwrbtnwake  experimental: set PM1_EN.PWRBTN_EN for the Deep
//                          Idle halt if macOS left it off (fixed-feature power
//                          button), restored right after the halt
//              -s0ixlanpm  every PCI Ethernet function for the Deep Idle halt:
//                          D3hot if left in D0, bus mastering off, Intel
//                          CTRL_EXT.DRV_LOAD cleared; restored at wake (#14)
//              (default)   AMT Serial-over-LAN (00:16.3) to D3hot for the Deep
//                          Idle halt, back to D0 at wake (#13); -s0ixnosold3 off
//              (default)   clear HPET comparators that equal the stopped main
//                          counter (AppleHPET leaves them at 0), which keeps the
//                          PMC from entering S0i2.0 / SLP_S0 (#11); -s0ixnohpetfix off
//              -s0ixgpuprobe  also probe an idle GPU (canary) and keep the last
//                          result in NVRAM (s0ix-gpu-last); for debugging
//              s0ixfn=N    bitmask of _DSM functions allowed to run, e.g.
//                          s0ixfn=0x18 = display off/on only (3,4),
//                          s0ixfn=0x60 = entry/exit only (5,6). Default: all.
//
//  SPDX-License-Identifier: BSD-3-Clause
//

#include "S0ixStandby.hpp"

static inline void snAdd(size_t &n, size_t cap, int r)
{
	if (r <= 0 || cap == 0 || n >= cap) return;
	size_t add = (size_t)r;
	n = (add < cap - n) ? (n + add) : (cap - 1);
}
#include <IOKit/IOLib.h>
#include <IOKit/acpi/IOACPIPlatformExpert.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/OSByteOrder.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <architecture/i386/pio.h>
#include <stdarg.h>
#include <libkern/libkern.h>

OSDefineMetaClassAndStructors(S0ixStandby, IOService)

#define LOG(fmt, ...)  s0ixLog(fmt, ##__VA_ARGS__)
#define DBG(fmt, ...)  do { if (gDebug) s0ixLog(fmt, ##__VA_ARGS__); } while (0)

static bool gDebug = false;

// ---------------------------------------------------------------------------
// Log ring: IOLog output from third-party kexts doesn't reliably reach dmesg
// or the unified log on recent macOS, so the last lines are also kept here and
// published as "Recent log". Safe from the sleep/wake actions (no allocation,
// no registry access); publishLog() copies it to the registry later.
// ---------------------------------------------------------------------------
static const unsigned kLogLines = 40;
static const unsigned kLogLen = 128;
static char gLogBuf[kLogLines][kLogLen];
static uint64_t gLogTime[kLogLines];
static uint32_t gLogNext;
static volatile bool gLogDirty;
static IOSimpleLock *gLogLock;

void s0ixLog(const char *fmt, ...)
{
	char line[kLogLen];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	IOLog("S0ixStandby: %s\n", line);

	uint64_t now = mach_absolute_time();
	IOInterruptState st = 0;
	if (gLogLock) st = IOSimpleLockLockDisableInterrupt(gLogLock);
	uint32_t i = gLogNext % kLogLines;
	memcpy(gLogBuf[i], line, sizeof(line));
	gLogTime[i] = now;
	gLogNext++;
	gLogDirty = true;
	if (gLogLock) IOSimpleLockUnlockEnableInterrupt(gLogLock, st);
}

void S0ixStandby::publishLog()
{
	if (!gLogDirty) return;
	IOInterruptState st = 0;
	if (gLogLock) st = IOSimpleLockLockDisableInterrupt(gLogLock);
	uint32_t next = gLogNext;
	gLogDirty = false;
	if (gLogLock) IOSimpleLockUnlockEnableInterrupt(gLogLock, st);

	uint32_t count = next < kLogLines ? next : kLogLines;
	OSArray *arr = OSArray::withCapacity(count ? count : 1);
	if (!arr) return;
	for (uint32_t k = 0; k < count; k++) {
		uint32_t i = (next - count + k) % kLogLines;
		char text[kLogLen];
		uint64_t t;
		// One line at a time under the lock (small stack, no allocation held).
		if (gLogLock) st = IOSimpleLockLockDisableInterrupt(gLogLock);
		memcpy(text, gLogBuf[i], sizeof(text));
		t = gLogTime[i];
		if (gLogLock) IOSimpleLockUnlockEnableInterrupt(gLogLock, st);
		text[kLogLen - 1] = 0;
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(t, &ns);
		char line[kLogLen + 24];
		snprintf(line, sizeof(line), "%llu.%03llu %s",
		         ns / 1000000000ULL, (ns / 1000000ULL) % 1000ULL, text);
		if (OSString *s = OSString::withCString(line)) {
			arr->setObject(s);
			s->release();
		}
	}
	setProperty("Recent log", arr);
	arr->release();
}

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

// GUIDs in the textual form used by ACPI ToUUID().
static const char *const kDsmGuid[] = {
	"c4eb40a0-6cd2-11e2-bcfd-0800200c9a66",   // Intel LPS0
	"11e00d56-ce64-47ce-837b-1f898f9aa461",   // Microsoft Modern Standby
	"e3f32452-febc-43ce-9039-932122d37721",   // AMD LPS0
};
static const char *const kFamilyName[] = { "Intel", "Microsoft", "AMD" };

// Function numbers
enum : uint32_t {
	kFnQuery = 0,
	// Intel and Microsoft
	kFnDisplayOff = 3, kFnDisplayOn = 4, kFnEntry = 5, kFnExit = 6,
	// Microsoft only
	kFnMsSleepEntry = 7, kFnMsSleepExit = 8,
	// AMD
	kFnAmdEntry = 2, kFnAmdExit = 3, kFnAmdDisplayOff = 4, kFnAmdDisplayOn = 5,
};

// Sleep/wake action priority: high = late in the sleep queue and early in the
// (reversed) wake queue, so _DSM entry runs after other sleep actions and _DSM
// exit before other wake actions.
static const uint32_t kActionPriority = 0x8000;

static const uint32_t kSleepTypeDeepIdle = 7;   // kIOPMSleepTypeDeepIdle
static const uint16_t kPm1RtcEn = 1u << 10;      // PM1_EN.RTC_EN (ACPI fixed event)
static const uint16_t kPm1PwrbtnEn = 1u << 8;    // PM1_EN.PWRBTN_EN / PM1_STS.PWRBTN_STS
static const uint8_t  kCmosAie  = 1u << 5;       // RTC register B: alarm interrupt enable
static inline uint8_t cmosRead(uint8_t reg) { outb(0x70, reg); return inb(0x71); }
static inline void cmosWrite(uint8_t reg, uint8_t v) { outb(0x70, reg); outb(0x71, v); }

// CMOS RAM byte for the sleep trace: 0x38-0x7F in the standard bank (0x70/0x71),
// 0x80-0xFF in the extended bank (0x72/0x73). Below 0x38 are the RTC registers,
// the status bytes and the standard checksum area.
static inline uint8_t cmosRamRead(uint8_t idx)
{
	if (idx & 0x80) { outb(0x72, idx); return inb(0x73); }
	outb(0x70, idx); return inb(0x71);
}
static inline void cmosRamWrite(uint8_t idx, uint8_t v)
{
	if (idx & 0x80) { outb(0x72, idx); outb(0x73, v); return; }
	outb(0x70, idx); outb(0x71, v);
}

enum : uint8_t {
	kTraceBoot = 0xA0, kTraceSleepStart, kTraceDsmEntry, kTraceSleepEnd, kTraceQuiesce,
	kTraceActive, kTraceWakeStart, kTraceWakeEnd, kTraceDone,
};

// ACPI ToUUID() byte order: first three fields little-endian, rest as written.
static bool guidToBytes(const char *s, uint8_t out[16])
{
	uint8_t raw[16];
	int n = 0;
	for (const char *p = s; *p && n < 32; p++) {
		if (*p == '-') continue;
		int v;
		if (*p >= '0' && *p <= '9') v = *p - '0';
		else if (*p >= 'a' && *p <= 'f') v = *p - 'a' + 10;
		else if (*p >= 'A' && *p <= 'F') v = *p - 'A' + 10;
		else return false;
		if (n & 1) raw[n / 2] |= (uint8_t)v; else raw[n / 2] = (uint8_t)(v << 4);
		n++;
	}
	if (n != 32) return false;
	static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
	for (int i = 0; i < 16; i++) out[i] = raw[order[i]];
	return true;
}

// --- CPU helpers -----------------------------------------------------------

static inline void cpuid(uint32_t leaf, uint32_t &a, uint32_t &b, uint32_t &c, uint32_t &d)
{
	asm volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(leaf), "c"(0));
}

static inline uint64_t rdmsr(uint32_t msr)
{
	uint32_t lo, hi;
	asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t rdtsc()
{
	uint32_t lo, hi;
	asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

// C-state residency MSRs (Intel SDM vol. 4). All count at TSC rate.
struct CState { const char *name; uint32_t msr; };
static const CState kCStates[] = {
	{ "PC2", 0x60D }, { "PC3", 0x3F8 }, { "PC6", 0x3F9 }, { "PC7", 0x3FA },
	{ "PC8", 0x630 }, { "PC9", 0x631 }, { "PC10", 0x632 },
	// Core C-state MSRs are per core: only read in the quiesce/active actions,
	// which XNU runs on the boot CPU around the Deep Idle halt.
};
static const uint32_t kMsrCoreC6 = 0x3FD, kMsrCoreC7 = 0x3FE;
enum : uint32_t {
	kPC2 = 1 << 0, kPC3 = 1 << 1, kPC6 = 1 << 2, kPC7 = 1 << 3,
	kPC8 = 1 << 4, kPC9 = 1 << 5, kPC10 = 1 << 6,
};

// Reading an MSR the CPU lacks raises #GP (a kernel panic), so only CPUs
// known to have them are measured. Family 6 client models with PC8-PC10
// (Haswell-ULT onwards), per the Intel SDM.
struct CpuModel { uint8_t model; uint32_t mask; };
static const uint32_t kAllUpToTGL = kPC2 | kPC3 | kPC6 | kPC7 | kPC8 | kPC9 | kPC10;
static const uint32_t kNewer      = kPC2 | kPC6 | kPC8 | kPC9 | kPC10;
static const CpuModel kModels[] = {
	{ 0x45, kAllUpToTGL },  // Haswell-ULT
	{ 0x3D, kAllUpToTGL },  // Broadwell-U
	{ 0x4E, kAllUpToTGL }, { 0x5E, kAllUpToTGL },   // Skylake
	{ 0x8E, kAllUpToTGL }, { 0x9E, kAllUpToTGL },   // Kaby/Coffee/Whiskey/Amber Lake
	{ 0x66, kAllUpToTGL },  // Cannon Lake
	{ 0x7D, kAllUpToTGL }, { 0x7E, kAllUpToTGL },   // Ice Lake
	{ 0xA5, kAllUpToTGL }, { 0xA6, kAllUpToTGL },   // Comet Lake
	{ 0x8C, kAllUpToTGL }, { 0x8D, kAllUpToTGL },   // Tiger Lake
	{ 0x97, kNewer }, { 0x9A, kNewer }, { 0xBE, kNewer },   // Alder Lake
	{ 0xB7, kNewer }, { 0xBA, kNewer }, { 0xBF, kNewer },   // Raptor Lake
	{ 0xAA, kNewer }, { 0xAC, kNewer },             // Meteor Lake
};

// MSR_PKG_CST_CONFIG_CONTROL (0xE2), Skylake+ client encoding of bits 3:0.
static const uint32_t kMsrPkgCstConfig = 0xE2;
static const char *pkgLimitName(uint32_t v)
{
	static const char *const names[] = { "C0/C1", "C2", "C3", "C6", "C7", "C7S", "C8", "C9", "C10" };
	return v < 9 ? names[v] : (v == 0xF ? "no limit" : "reserved");
}

// Returns the readable C-state mask for this CPU, 0 if unknown/unsupported.
static uint32_t cstateSupport(uint32_t &modelOut)
{
	uint32_t a, b, c, d;
	cpuid(0, a, b, c, d);
	if (!(b == 0x756e6547 && d == 0x49656e69 && c == 0x6c65746e))   // "GenuineIntel"
		return 0;
	cpuid(1, a, b, c, d);
	uint32_t family = (a >> 8) & 0xF;
	uint32_t model = ((a >> 4) & 0xF) | (((a >> 16) & 0xF) << 4);
	modelOut = model;
	if (family != 6) return 0;
	for (const auto &m : kModels)
		if (m.model == model) return m.mask;
	return 0;
}

// AMD (and Hygon): XNU's Deep Idle halt, pmCPUHalt(PM_HALT_SLEEP), only parks
// the CPU in a wakeable state through a registered CPU power-management
// handler (pmDispatch: Intel XCPM / AppleIntelCPUPowerManagement). Without
// one it stops the CPU with interrupts off (osfmk/i386/pmCPU.c), so the first
// Deep Idle sleep never wakes. Reported on a Ryzen 5 5500U, with and without
// the _DSM calls.
static bool cpuIsAMD()
{
	uint32_t a, b, c, d;
	cpuid(0, a, b, c, d);
	bool amd   = b == 0x68747541 && d == 0x69746e65 && c == 0x444d4163;   // "AuthenticAMD"
	bool hygon = b == 0x6f677948 && d == 0x6e65476e && c == 0x656e6975;   // "HygonGenuine"
	return amd || hygon;
}

static bool bootArg(const char *name)
{
	int dummy = 0;
	return PE_parse_boot_argn(name, &dummy, sizeof(dummy));
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool S0ixStandby::start(IOService *provider)
{
	if (bootArg("-s0ixoff")) {
		LOG("disabled by -s0ixoff");
		return false;
	}
	gDebug = bootArg("-s0ixdbg");
	pmcDump = bootArg("-s0ixpmcdump");
	d3Unbound = bootArg("-s0ixd3");
	dsmEnabled = !bootArg("-s0ixnodsm");
	// GPU reset at Deep Idle wake: on by default (Gen11/Gen12 iGPU only,
	// decided in setupGPU); -s0ixnogpureset turns it off. -s0ixgpuprobe adds
	// the full probe (canary, NVRAM record); -s0ixgpureset forces the reset
	// even when WhateverXe reports that it keeps the retained GT
	// (TGLS0SleepHookRouted, see gpuDriverKeepsState).
	gpuProbe = bootArg("-s0ixgpuprobe");
	gpuReset = !bootArg("-s0ixnogpureset");
	gpuResetForced = bootArg("-s0ixgpureset");
	wifiPM = bootArg("-s0ixwifipm");
	sataPM = bootArg("-s0ixsatapm");
	hdaCgMask = bootArg("-s0ixhdapm") ? 0x00FB09FFu : 0u;
	ishPM = bootArg("-s0ixishpm");
	solPM = !bootArg("-s0ixnosold3");   // on by default since 0.5.15
	lanPM = bootArg("-s0ixlanpm");
	if (!solPM) setProperty("SOL PCI PM", "off (-s0ixnosold3)");
	{ uint32_t m = 0; if (PE_parse_boot_argn("s0ixhdacg", &m, sizeof(m))) hdaCgMask = m; }
	// s0ixhdapg=0xNN: PGCTL value for the halt instead of ADSPPGD=0/LSRMD=1
	// (HDA power gating for S0i3.0, brandonedley #7); needs -s0ixhdapm.
	{ uint32_t v = 0; if (PE_parse_boot_argn("s0ixhdapg", &v, sizeof(v))) { hdaPgValue = v; hdaPgSet = true; } }
	refclkWA = bootArg("-s0ixrefclk");
	acNoRtc = bootArg("-s0ixacnortc");
	ecWake = bootArg("-s0ixecwake");
	uint32_t fn = 0;
	if (PE_parse_boot_argn("s0ixfn", &fn, sizeof(fn)))
		fnAllow = fn;

	if (!gLogLock) gLogLock = IOSimpleLockAlloc();
	if (!IOService::start(provider))
		return false;

	if (cpuIsAMD()) {
		// Stay out of the sleep path: no platform actions, no _DSM calls.
		setProperty("Deep Idle", "unsupported on AMD: XNU has no CPU power-management halt handler there, "
		            "the CPU cannot wake from Deep Idle. Remove SSDT-DEEPIDLE.");
		LOG("AMD CPU: Deep Idle cannot wake on this platform (no XNU halt handler); "
		    "not registering sleep/wake actions. Remove SSDT-DEEPIDLE.");
		publishLog();
		registerService();
		return true;
	}

	lps0 = OSDynamicCast(IOACPIPlatformDevice, provider);
	if (!lps0) {
		LOG("provider is not an ACPI device");
		return false;
	}
	lps0->retain();

	if (!probeDsm() && dsmEnabled)
		LOG("no supported LPS0 _DSM found on %s; meter only", lps0->getName());

	bool meter = setupMeter();
	setupHpetFix();
	if (!meter)
		LOG("no usable LPIT SLP_S0 counter; residency will not be reported");
	if (pmcDump && counterPage) {
		for (uint32_t i = 0; i < 1024; i++) pmcAtBoot[i] = counterPage[i];
		if (OSData *d = OSData::withBytes(pmcAtBoot, sizeof(pmcAtBoot))) {
			setProperty("PMC page at boot", d);
			d->release();
		}
		char hex[24];
		snprintf(hex, sizeof(hex), "0x%llx", (unsigned long long)(counterAddr & ~0xFFFULL));
		setProperty("PMC page address", hex);
	}

	uint32_t model = 0;
	cstateMask = cstateSupport(model);
	if (bootArg("-s0ixnocst")) cstateMask = 0;
	cpuModel = model;
	lpmSupported = (model == 0x8Cu || model == 0x8Du || model == 0x97u || model == 0x9Au ||
	                model == 0xBEu || model == 0xB7u || model == 0xBAu || model == 0xBFu);
	setProperty("CPU model", (unsigned long long)model, 32);
	setupBlockerReport(model);
	setProperty("C-state meter", cstateMask != 0);
	if (cstateMask) {
		// Package C-state limit: a value below C10 caps how deep the package
		// can go in Deep Idle, whatever the devices do.
		uint64_t e2 = rdmsr(kMsrPkgCstConfig);
		char buf[96];
		snprintf(buf, sizeof(buf), "0x%llx: limit %s, CFG lock %s, pkg demotion %s/%s",
		         (unsigned long long)e2, pkgLimitName((uint32_t)(e2 & 0xF)),
		         (e2 & (1ULL << 15)) ? "on" : "off",
		         (e2 & (1ULL << 27)) ? "on" : "off", (e2 & (1ULL << 28)) ? "undemote on" : "undemote off");
		setProperty("PKG_CST_CONFIG_CONTROL", buf);
		LOG("MSR 0xE2 %s", buf);
	}

	workLoop = IOWorkLoop::workLoop();
	if (workLoop) {
		publishTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::publishTimerFired);
		if (publishTimer && workLoop->addEventSource(publishTimer) != kIOReturnSuccess)
			OSSafeReleaseNULL(publishTimer);
		if (d3Unbound) {
			d3Lock = IOLockAlloc();
			scanTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::scanTimerFired);
			if (scanTimer && workLoop->addEventSource(scanTimer) != kIOReturnSuccess)
				OSSafeReleaseNULL(scanTimer);
			// Drivers keep loading after us: scan once boot has settled.
			if (scanTimer) scanTimer->setTimeoutMS(60000);
		}
	}
	setProperty("D3 unbound devices", d3Unbound);

	if (wifiPM && workLoop) {
		// The Wi-Fi driver must be attached first: set up 30 s after boot.
		wifiTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::wifiTimerFired);
		if (wifiTimer && workLoop->addEventSource(wifiTimer) != kIOReturnSuccess)
			OSSafeReleaseNULL(wifiTimer);
		if (wifiTimer) wifiTimer->setTimeoutMS(30000);
		setProperty("Wi-Fi PCI PM", "pending (set up 30 s after boot)");
	}

	if (workLoop) {
		// AppleAHCI attaches early, but its ports settle later: 30 s after boot.
		sataTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::sataTimerFired);
		if (sataTimer && workLoop->addEventSource(sataTimer) != kIOReturnSuccess)
			OSSafeReleaseNULL(sataTimer);
		if (sataTimer) sataTimer->setTimeoutMS(30000);
		setProperty("SATA PCI PM", sataPM ? "pending (set up 30 s after boot)" : "observe only (boot-arg -s0ixsatapm)");
	}

	if (acNoRtc) {
		if (setupRtcBlock() && workLoop) {
			acTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::acTimerFired);
			if (acTimer && workLoop->addEventSource(acTimer) != kIOReturnSuccess)
				OSSafeReleaseNULL(acTimer);
			if (acTimer) acTimer->setTimeoutMS(5000);
		}
	} else {
		setProperty("AC RTC wake block", "off (boot-arg -s0ixacnortc)");
	}

	traceSetup();
	setupWakeInfo();

	if (workLoop) {
		battTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::battTimerFired);
		if (battTimer && workLoop->addEventSource(battTimer) != kIOReturnSuccess)
			OSSafeReleaseNULL(battTimer);
		if (battTimer) battTimer->setTimeoutMS(30000);
		setProperty("Battery full state", "pending (first check 30 s after boot)");
	}

	if ((gpuProbe || gpuReset) && !setupGPU() && gpuTries < 100 && workLoop) {
		// The iGPU nub may not be published yet this early: retry.
		gpuTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::gpuTimerFired);
		if (gpuTimer && workLoop->addEventSource(gpuTimer) != kIOReturnSuccess)
			OSSafeReleaseNULL(gpuTimer);
		if (gpuTimer) gpuTimer->setTimeoutMS(10000);
	}

	setProperty("DSM enabled", dsmEnabled);
	{
		char f[16];
		snprintf(f, sizeof(f), "0x%x", fnAllow);
		setProperty("DSM function filter", f);
	}
	setProperty("Sleep count", (unsigned long long)0, 32);

	// Register for the sleep/wake platform action queues. XNU installs these
	// after start() succeeds (IOService.cpp, IOInstallServiceSleepPlatformActions).
	setProperty("IOPlatformSleepAction", (unsigned long long)kActionPriority, 32);
	setProperty("IOPlatformWakeAction", (unsigned long long)kActionPriority, 32);
	if (cstateMask || (pmcDump && counterPage) || gatingPtr || pm1EnPort || gpe0StsPort || traceByte) {
		// Boot-CPU snapshot right around the Deep Idle halt (MSR/MMIO reads only).
		setProperty("IOPlatformQuiesceAction", (unsigned long long)kActionPriority, 32);
		setProperty("IOPlatformActiveAction", (unsigned long long)kActionPriority, 32);
	}

	if (workLoop && gatingPtr) {
		liveTimer = IOTimerEventSource::timerEventSource(this, &S0ixStandby::liveTimerFired);
		if (liveTimer && workLoop->addEventSource(liveTimer) != kIOReturnSuccess)
			OSSafeReleaseNULL(liveTimer);
		if (liveTimer) liveTimer->setTimeoutMS(10000);
	}

	registerService();
	LOG("started on %s (Intel 0x%x, Microsoft 0x%x, AMD 0x%x, dsm %s)",
	    lps0->getName(), dsmMask[kIntel], dsmMask[kMicrosoft], dsmMask[kAMD],
	    dsmEnabled ? "on" : "off");
	publishLog();
	return true;
}

void S0ixStandby::stop(IOService *provider)
{
	if (publishTimer) {
		publishTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(publishTimer);
	}
	if (scanTimer) {
		scanTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(scanTimer);
	}
	if (liveTimer) {
		liveTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(liveTimer);
	}
	if (gpuTimer) {
		gpuTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(gpuTimer);
	}
	if (wifiTimer) {
		wifiTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(wifiTimer);
	}
	if (sataTimer) {
		sataTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(sataTimer);
	}
	if (acTimer) {
		acTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(acTimer);
	}
	if (battTimer) {
		battTimer->cancelTimeout();
		if (workLoop) workLoop->removeEventSource(battTimer);
	}
	IOService::stop(provider);
}

void S0ixStandby::free()
{
	if (IOSimpleLock *l = gLogLock) {
		gLogLock = nullptr;
		IOSimpleLockFree(l);
	}
	OSSafeReleaseNULL(publishTimer);
	OSSafeReleaseNULL(scanTimer);
	OSSafeReleaseNULL(liveTimer);
	OSSafeReleaseNULL(gpuTimer);
	OSSafeReleaseNULL(wifiTimer);
	OSSafeReleaseNULL(wifiDev);
	OSSafeReleaseNULL(sataTimer);
	sataAbar = nullptr;
	OSSafeReleaseNULL(sataMap);
	OSSafeReleaseNULL(sataDev);
	OSSafeReleaseNULL(hdaDev);
	OSSafeReleaseNULL(solDev);
	ishReg = nullptr;
	OSSafeReleaseNULL(ishMap);
	OSSafeReleaseNULL(ishDev);
	for (uint32_t k = 0; k < lanCount; k++) { OSSafeReleaseNULL(lan[k].map); OSSafeReleaseNULL(lan[k].dev); }
	OSSafeReleaseNULL(acTimer);
	OSSafeReleaseNULL(battTimer);
	OSSafeReleaseNULL(workLoop);
	gpuMMIO = nullptr;
	OSSafeReleaseNULL(gpuMap);
	OSSafeReleaseNULL(gpuDev);
	for (uint32_t i = 0; i < d3Count; i++) OSSafeReleaseNULL(d3Dev[i]);
	d3Count = 0;
	if (d3Lock) { IOLockFree(d3Lock); d3Lock = nullptr; }
	counter = nullptr;
	counterPage = nullptr;
	OSSafeReleaseNULL(counterMap);
	hpetReg = nullptr;
	OSSafeReleaseNULL(hpetMap);
	OSSafeReleaseNULL(lps0);
	OSSafeReleaseNULL(ipNames);
	OSSafeReleaseNULL(ipIgnore);
	gatingPtr = nullptr;
	IOService::free();
}

// ---------------------------------------------------------------------------
// LPS0 _DSM
// ---------------------------------------------------------------------------

IOReturn S0ixStandby::callDsm(Family family, uint32_t function, uint64_t *intResult)
{
	uint8_t guid[16];
	if (!lps0 || !guidToBytes(kDsmGuid[family], guid))
		return kIOReturnBadArgument;

	// _DSM(UUID, Revision, Function, Arguments). Revision 0 for all three
	// families [verify against each spec; HP's _DSM ignores Arg1].
	OSData   *uuid = OSData::withBytes(guid, sizeof(guid));
	OSNumber *rev  = OSNumber::withNumber((unsigned long long)0, 32);
	OSNumber *fn   = OSNumber::withNumber((unsigned long long)function, 32);
	OSArray  *args = OSArray::withCapacity(1);
	if (!uuid || !rev || !fn || !args) {
		OSSafeReleaseNULL(uuid); OSSafeReleaseNULL(rev); OSSafeReleaseNULL(fn); OSSafeReleaseNULL(args);
		return kIOReturnNoMemory;
	}

	OSObject *params[4] = { uuid, rev, fn, args };
	OSObject *result = nullptr;
	IOReturn ret = lps0->evaluateObject("_DSM", &result, params, 4);

	if (ret == kIOReturnSuccess && intResult) {
		*intResult = 0;
		if (OSData *d = OSDynamicCast(OSData, result)) {
			uint64_t v = 0;
			unsigned len = d->getLength() < 8 ? d->getLength() : 8;
			const uint8_t *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
			for (unsigned i = 0; b && i < len; i++) v |= (uint64_t)b[i] << (8 * i);
			*intResult = v;
		} else if (OSNumber *n = OSDynamicCast(OSNumber, result)) {
			*intResult = n->unsigned64BitValue();
		}
	}

	OSSafeReleaseNULL(result);
	uuid->release(); rev->release(); fn->release(); args->release();
	DBG("_DSM %s fn %u -> 0x%x", kFamilyName[family], function, ret);
	return ret;
}

bool S0ixStandby::probeDsm()
{
	bool any = false;
	for (uint32_t f = 0; f < kFamilyCount; f++) {
		uint64_t mask = 0;
		if (callDsm(static_cast<Family>(f), kFnQuery, &mask) == kIOReturnSuccess && (mask & 1)) {
			dsmMask[f] = (uint32_t)mask;
			any = true;
		}
		char key[48];
		snprintf(key, sizeof(key), "DSM %s mask", kFamilyName[f]);
		setProperty(key, (unsigned long long)dsmMask[f], 32);
	}
	return any;
}

void S0ixStandby::runIf(Family family, uint32_t function)
{
	if (!(dsmMask[family] & (1U << function)))
		return;
	if (!(fnAllow & (1U << function))) {
		DBG("_DSM %s fn %u skipped (s0ixfn)", kFamilyName[family], function);
		return;
	}
	DBG("_DSM %s fn %u ...", kFamilyName[family], function);
	IOReturn r = callDsm(family, function);
	if (r != kIOReturnSuccess)
		LOG("_DSM %s fn %u failed: 0x%x", kFamilyName[family], function, r);
}

// Order follows the specs (and Linux s2idle): display off, then entry.
void S0ixStandby::dsmEntry()
{
	if (dsmMask[kAMD]) runIf(kAMD, kFnAmdDisplayOff);
	else               runIf(kIntel, kFnDisplayOff);
	runIf(kMicrosoft, kFnDisplayOff);

	if (dsmMask[kAMD]) runIf(kAMD, kFnAmdEntry);
	else               runIf(kIntel, kFnEntry);
	runIf(kMicrosoft, kFnMsSleepEntry);
	runIf(kMicrosoft, kFnEntry);
}

// Exact reverse: exit, then display on.
void S0ixStandby::dsmExit()
{
	runIf(kMicrosoft, kFnExit);
	runIf(kMicrosoft, kFnMsSleepExit);
	if (dsmMask[kAMD]) runIf(kAMD, kFnAmdExit);
	else               runIf(kIntel, kFnExit);

	runIf(kMicrosoft, kFnDisplayOn);
	if (dsmMask[kAMD]) runIf(kAMD, kFnAmdDisplayOn);
	else               runIf(kIntel, kFnDisplayOn);
}

// ---------------------------------------------------------------------------
// LPIT SLP_S0 residency meter
// ---------------------------------------------------------------------------

// IOACPIPlatformExpert::getACPITableData() is protected. A derived type may
// form a pointer to it; calling through that pointer dispatches to the real
// (AppleACPIPlatformExpert) implementation. Never instantiated.
struct ACPITableAccess : public IOACPIPlatformExpert {
	static const OSData *get(IOACPIPlatformExpert *pe, const char *name, UInt32 instance) {
		auto fn = &ACPITableAccess::getACPITableData;
		return (pe->*fn)(name, instance);
	}
};

bool S0ixStandby::setupMeter()
{
	// Preferred: ask the ACPI platform expert for the table. Fallback: the
	// "ACPI Tables" registry property some macOS versions publish.
	const OSData *lpit = nullptr;
	const char *source = "none";
	IOService *pe = getPlatform();
	if (IOACPIPlatformExpert *acpi = OSDynamicCast(IOACPIPlatformExpert, pe)) {
		lpit = ACPITableAccess::get(acpi, "LPIT", 0);
		if (lpit) source = "getACPITableData";
	}
	if (!lpit && pe) {
		if (OSDictionary *tables = OSDynamicCast(OSDictionary, pe->getProperty("ACPI Tables"))) {
			lpit = OSDynamicCast(OSData, tables->getObject("LPIT"));
			if (lpit) source = "ACPI Tables property";
		}
	}
	setProperty("LPIT source", source);
	if (!lpit || lpit->getLength() < 36) {
		setProperty("LPIT status", lpit ? "too short" : "not found");
		return false;
	}

	const uint8_t *t = static_cast<const uint8_t *>(lpit->getBytesNoCopy());
	uint32_t tableLen = OSReadLittleInt32(t, 4);
	if (tableLen > lpit->getLength()) tableLen = lpit->getLength();

	// LPI descriptors follow the 36-byte header. Native C-state descriptor:
	//   +0 type(4) +4 length(4) +8 uid(2) +12 flags(4) +16 entry trigger GAS(12)
	//   +28 residency(4) +32 latency(4) +36 residency counter GAS(12) +48 frequency(8)
	for (uint32_t off = 36; off + 56 <= tableLen; ) {
		const uint8_t *d = t + off;
		uint32_t type = OSReadLittleInt32(d, 0), len = OSReadLittleInt32(d, 4);
		if (len < 8 || off + len > tableLen) break;
		uint32_t flags = OSReadLittleInt32(d, 12);
		uint8_t space = d[36], bits = d[37];
		uint64_t addr = OSReadLittleInt64(d, 40), freq = OSReadLittleInt64(d, 48);
		bool disabled = flags & 1, noCounter = flags & 2;

		DBG("LPIT desc type %u flags 0x%x space %u bits %u addr 0x%llx freq %llu",
		    type, flags, space, bits, addr, freq);

		// Prefer the last enabled descriptor with a SystemMemory counter: on
		// Intel client platforms that is the SLP_S0 (S0ix) residency counter.
		if (type == 0 && !disabled && !noCounter && space == 0 && addr && (bits == 32 || bits == 64)) {
			// Map the whole 4 KB page (same MMIO page; lets -s0ixpmcdump read
			// its neighbours too). The counter must not straddle the page.
			uint64_t page = addr & ~0xFFFULL, pageOff = addr & 0xFFF;
			IOMemoryDescriptor *md = (pageOff + bits / 8 <= 0x1000)
				? IOMemoryDescriptor::withPhysicalAddress(page, 0x1000, kIODirectionIn) : nullptr;
			if (md) {
				IOMemoryMap *map = md->map(kIOMapInhibitCache);
				md->release();
				if (map) {
					OSSafeReleaseNULL(counterMap);
					counterMap = map;
					counterPage = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
					counter = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + pageOff);
					counterBits = bits;
					counterFreq = freq;
					counterAddr = addr;
				}
			}
		}
		off += len;
	}

	if (!counter) {
		setProperty("LPIT status", "no usable SystemMemory residency counter");
		return false;
	}
	setProperty("LPIT status", "ok");

	// The LPIT physical address (the map's getPhysicalAddress() would return
	// an IOMMU-translated address when VT-d is active).
	char hex[24];
	snprintf(hex, sizeof(hex), "0x%llx", (unsigned long long)counterAddr);
	setProperty("Residency counter address", hex);
	setProperty("Residency counter frequency", (unsigned long long)counterFreq, 64);
	uint64_t v = 0;
	readCounter(v);
	setProperty("Residency counter at start", (unsigned long long)v, 64);
	LOG("LPIT residency counter at 0x%llx, %u-bit, %llu Hz, now %llu",
	    (unsigned long long)counterAddr, counterBits, counterFreq, v);
	return true;
}

bool S0ixStandby::readCounter(uint64_t &value)
{
	if (!counter) return false;
	if (counterBits == 64) {
		uint32_t lo, hi, hi2;
		do { hi = counter[1]; lo = counter[0]; hi2 = counter[1]; } while (hi != hi2);
		value = ((uint64_t)hi << 32) | lo;
	} else {
		value = counter[0];
	}
	return true;
}

// ---------------------------------------------------------------------------
// SLP_S0 blocker report
// ---------------------------------------------------------------------------

// Fabric/infrastructure IPs that are normally still powered at the moment the
// CPU halts; everything else still powered there is a likely S0ix blocker.
static bool isInfrastructureIP(const char *n)
{
	static const char *const prefixes[] = { "PMC", "OPI", "SBR", "PSF", "CSME", "NPK_AON", "RES_" };
	for (const char *p : prefixes) {
		size_t l = strlen(p);
		if (!strncmp(n, p, l)) return true;
	}
	return false;
}

void S0ixStandby::setupBlockerReport(uint32_t cpuModel)
{
	setProperty("SLP_S0 blocker report", "unavailable");
	if (!counterPage || !counterAddr) return;
	OSDictionary *all = OSDynamicCast(OSDictionary, getProperty("S0ixPlatforms"));
	if (!all) return;
	char key[16];
	snprintf(key, sizeof(key), "cpu-%x", cpuModel);
	OSDictionary *pf = OSDynamicCast(OSDictionary, all->getObject(key));
	if (!pf) return;
	OSNumber *off = OSDynamicCast(OSNumber, pf->getObject("Gating offset from SLP_S0 counter"));
	OSNumber *len = OSDynamicCast(OSNumber, pf->getObject("Gating bytes"));
	OSArray *names = OSDynamicCast(OSArray, pf->getObject("IP names"));
	if (!off || !len || !names) return;

	uint64_t reg = counterAddr + off->unsigned64BitValue();
	uint32_t bytes = len->unsigned32BitValue();
	uint64_t page = counterAddr & ~0xFFFULL;
	// Must be dword aligned, fit our buffer and lie in the page already mapped.
	if ((reg & 3) || bytes == 0 || bytes > sizeof(gatingAtHalt) || reg < page || reg + bytes > page + 0x1000)
		return;
	gatingPtr = counterPage + (reg - page) / 4;
	gatingBytes = bytes;
	ipNames = names;
	ipNames->retain();
	if (OSArray *ign = OSDynamicCast(OSArray, pf->getObject("Non-blocking IPs"))) {
		ipIgnore = ign;
		ipIgnore->retain();
	}
	if (OSString *n = OSDynamicCast(OSString, pf->getObject("Name")))
		setProperty("SLP_S0 blocker report", n);
}

OSArray *S0ixStandby::blockerNames(const uint8_t *b, char *line, size_t lineSize)
{
	OSArray *blockers = OSArray::withCapacity(8);
	size_t n = 0;
	if (lineSize) line[0] = 0;
	for (uint32_t i = 0; i < gatingBytes * 8 && i < ipNames->getCount(); i++) {
		bool gated = (b[i / 8] >> (i % 8)) & 1;
		OSString *name = OSDynamicCast(OSString, ipNames->getObject(i));
		if (gated || !name || isInfrastructureIP(name->getCStringNoCopy()))
			continue;
		bool ignored = false;
		for (unsigned j = 0; ipIgnore && j < ipIgnore->getCount(); j++)
			if (OSString *ig = OSDynamicCast(OSString, ipIgnore->getObject(j)))
				if (ig->isEqualTo(name)) { ignored = true; break; }
		if (ignored)
			continue;
		if (blockers) blockers->setObject(name);
		if (n + 1 < lineSize)
			snAdd(n, lineSize, snprintf(line + n, lineSize - n, " %s", name->getCStringNoCopy()));
	}
	return blockers;
}

void S0ixStandby::liveTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
	if (S0ixStandby *self = OSDynamicCast(S0ixStandby, owner)) {
		self->publishLiveBlockers();
		sender->setTimeoutMS(10000);
	}
}

// Same report while awake (every 10 s). Many IPs are legitimately on while
// the system runs; useful to see whether a given IP ever powers down.
void S0ixStandby::publishLiveBlockers()
{
	if (!gatingPtr || !ipNames) return;
	uint32_t now[8] {};
	for (uint32_t i = 0; i < (gatingBytes + 3) / 4; i++) now[i] = gatingPtr[i];
	char line[256];
	if (OSArray *a = blockerNames(reinterpret_cast<const uint8_t *>(now), line, sizeof(line))) {
		setProperty("Live SLP_S0 blockers", a);
		a->release();
	}
}

void S0ixStandby::publishBlockers()
{
	if (!snap.gatingValid || !ipNames) return;
	snap.gatingValid = false;
	const uint8_t *b = reinterpret_cast<const uint8_t *>(snap.gatingAtHalt);
	char line[256];
	size_t n = 0;
	if (OSArray *blockers = blockerNames(b, line, sizeof(line))) {
		n = blockers->getCount();
		setProperty("Last SLP_S0 blockers at halt", blockers);
		blockers->release();
	}
	char raw[80]; size_t r = 0; raw[0] = 0;
	for (uint32_t i = 0; i < gatingBytes && r + 1 < sizeof(raw); i++)
		snAdd(r, sizeof(raw), snprintf(raw + r, sizeof(raw) - r, "%02x", b[i]));
	setProperty("Last gating status at halt", raw);
	// With SLP_S0 counted for the sleep, whatever was still powered at the
	// halt didn't block it (e.g. CNVI on TGL/ADL/RPL: it matters for S0i3.0).
	LOG("IPs still powered at the Deep Idle halt (%s):%s",
	    lastResUs ? "SLP_S0 reached, so not blocking it" : "likely S0ix blockers", n ? line : " none");
}

// ---------------------------------------------------------------------------
// Driverless PCI endpoints -> D3hot during Deep Idle (-s0ixd3)
// ---------------------------------------------------------------------------

void S0ixStandby::scanTimerFired(OSObject *owner, IOTimerEventSource *)
{
	if (S0ixStandby *self = OSDynamicCast(S0ixStandby, owner))
		self->scanUnbound();
}

void S0ixStandby::scanUnbound()
{
	if (!d3Unbound || !d3Lock) return;
	OSDictionary *match = serviceMatching("IOPCIDevice");
	if (!match) return;
	OSIterator *it = getMatchingServices(match);
	match->release();
	if (!it) return;

	IOPCIDevice *found[kMaxD3] {};
	UInt8 cap[kMaxD3] {};
	uint32_t n = 0;
	OSArray *names = OSArray::withCapacity(kMaxD3);

	while (OSObject *o = it->getNextObject()) {
		IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
		if (!dev)
			continue;
		uint32_t cls = dev->configRead32(kIOPCIConfigClassCode) >> 8;   // class/subclass/prog-if
		uint8_t base = (cls >> 16) & 0xFF;
		if (dev->getClient())                         // has a driver (or a nub)
			continue;
		if (base == 0x06 || base == 0x03 || base == 0x05)   // bridges, display, memory: never
			continue;
		if (ishPM && dev->getBusNumber() == 0 && dev->getDeviceNumber() == 0x12 && dev->getFunctionNumber() == 0 &&
		    (dev->configRead32(kIOPCIConfigVendorID) & 0xFFFFu) == 0x8086u)
			continue;                                       // managed via ISHTP D0i3 (-s0ixishpm), never D3hot
		UInt8 pm = 0;
		if (!dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) || !pm)
			continue;
		if (n >= kMaxD3) break;
		dev->retain();
		found[n] = dev;
		cap[n] = pm;
		n++;
		if (names) {
			char buf[48];
			uint32_t id = dev->configRead32(kIOPCIConfigVendorID);
			snprintf(buf, sizeof(buf), "%02x:%02x.%x %04x:%04x class %06x",
			         dev->getBusNumber(), dev->getDeviceNumber(), dev->getFunctionNumber(),
			         id & 0xFFFF, id >> 16, cls);
			if (OSString *str = OSString::withCString(buf)) { names->setObject(str); str->release(); }
		}
	}
	it->release();

	IOLockLock(d3Lock);
	for (uint32_t i = 0; i < d3Count; i++) OSSafeReleaseNULL(d3Dev[i]);
	for (uint32_t i = 0; i < n; i++) { d3Dev[i] = found[i]; d3Cap[i] = cap[i]; }
	d3Count = n;
	IOLockUnlock(d3Lock);

	if (names) { setProperty("D3 devices", names); names->release(); }
	LOG("%u driverless PCI endpoint(s) put in D3hot", n);

	// They have no driver, so nothing uses them: keep them in D3hot while
	// awake too. Gives firmware-managed blocks (e.g. ISH) time to power down
	// before the next sleep.
	IOLockLock(d3Lock);
	for (uint32_t i = 0; i < d3Count; i++) {
		UInt16 pmcsr = d3Dev[i]->configRead16(d3Cap[i] + 4);
		if ((pmcsr & 3) == 0)
			d3Dev[i]->configWrite16(d3Cap[i] + 4, (UInt16)((pmcsr & ~3) | 3));
	}
	IOLockUnlock(d3Lock);
}

void S0ixStandby::wifiTimerFired(OSObject *owner, IOTimerEventSource *)
{
	if (S0ixStandby *self = OSDynamicCast(S0ixStandby, owner))
		if (!self->setupWifiPM() && ++self->wifiTries < 6 && self->wifiTimer)
			self->wifiTimer->setTimeoutMS(10000);
}

// Wi-Fi = PCI class 0x0280 (network, other) with a driver attached.
bool S0ixStandby::setupWifiPM()
{
	OSDictionary *match = serviceMatching("IOPCIDevice");
	if (!match) return false;
	OSIterator *it = getMatchingServices(match);
	match->release();
	if (!it) return false;
	IOPCIDevice *found = nullptr;
	while (OSObject *o = it->getNextObject()) {
		IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
		if (!dev || (dev->configRead32(kIOPCIConfigClassCode) >> 16) != 0x0280 || !dev->getClient())
			continue;
		found = dev;
		found->retain();
		break;
	}
	it->release();
	if (!found) { setProperty("Wi-Fi PCI PM", "no Wi-Fi function with a driver yet"); return false; }

	UInt8 pm = 0;
	found->findPCICapability(kIOPCIPowerManagementCapability, &pm);
	IOReturn ret = found->enablePCIPowerManagement(kPCIPMCSPowerStateD3);
	char buf[96];
	uint32_t id = found->configRead32(kIOPCIConfigVendorID);
	snprintf(buf, sizeof(buf), "%02x:%02x.%x %04x:%04x: D3 for sleep %s (0x%x)",
	         found->getBusNumber(), found->getDeviceNumber(), found->getFunctionNumber(),
	         id & 0xFFFF, id >> 16, ret == kIOReturnSuccess ? "enabled" : "refused", ret);
	setProperty("Wi-Fi PCI PM", buf);
	LOG("Wi-Fi %s", buf);
	if (ret != kIOReturnSuccess || !pm) { found->release(); return true; }   // done, nothing to sample
	wifiDev = found;
	wifiPmCap = pm;
	return true;
}

void S0ixStandby::sataTimerFired(OSObject *owner, IOTimerEventSource *)
{
	if (S0ixStandby *self = OSDynamicCast(S0ixStandby, owner))
		if (!self->setupSataPM() && ++self->sataTries < 6 && self->sataTimer)
			self->sataTimer->setTimeoutMS(10000);
}

static const char *sataIpmName(uint32_t ssts)
{
	if (ssts == 0xFFFFFFFFu) return "not read";
	switch ((ssts >> 8) & 0xF) {
		case 0: return "no device";
		case 1: return "active";
		case 2: return "partial";
		case 6: return "slumber";
		case 8: return "DevSleep";
		default: return "unknown";
	}
}

// Intel AHCI = PCI class 0x0106 (SATA, AHCI) on bus 0, vendor 0x8086, driver attached.
bool S0ixStandby::setupSataPM()
{
	OSDictionary *match = serviceMatching("IOPCIDevice");
	if (!match) return false;
	OSIterator *it = getMatchingServices(match);
	match->release();
	if (!it) return false;
	IOPCIDevice *found = nullptr;
	while (OSObject *o = it->getNextObject()) {
		IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
		if (!dev || dev->getBusNumber() != 0 || (dev->configRead32(kIOPCIConfigVendorID) & 0xFFFF) != 0x8086 ||
		    (dev->configRead32(kIOPCIConfigClassCode) >> 16) != 0x0106 || !dev->getClient())
			continue;
		found = dev;
		found->retain();
		break;
	}
	it->release();
	if (!found) { setProperty("SATA PCI PM", "no Intel AHCI controller with a driver yet"); return false; }

	UInt8 pm = 0;
	found->findPCICapability(kIOPCIPowerManagementCapability, &pm);
	// ABAR (BAR5): CAP2 and the first implemented port with a device (PxSSTS.DET = 3).
	if (IOMemoryMap *m = found->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5, kIOMapInhibitCache)) {
		if (m->getLength() >= 0x180) {
			sataMap = m;
			sataAbar = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
			sataCap2 = sataAbar[0x24 / 4];
			uint32_t pi = sataAbar[0x0C / 4];
			for (int32_t i = 0; i < 32 && (uint64_t)(0x100 + i * 0x80 + 0x80) <= m->getLength(); i++) {
				if (!(pi & (1u << i))) continue;
				if ((sataAbar[(0x100 + i * 0x80 + 0x28) / 4] & 0xF) == 3) { sataPort = i; break; }
			}
		} else {
			m->release();
		}
	}

	char buf[192];
	uint32_t id = found->configRead32(kIOPCIConfigVendorID);
	int n = snprintf(buf, sizeof(buf), "%02x:%02x.%x %04x:%04x: ",
	                 found->getBusNumber(), found->getDeviceNumber(), found->getFunctionNumber(),
	                 id & 0xFFFF, id >> 16);
	size_t len = n > 0 ? (size_t)n : 0;
	if (sataPM) {
		IOReturn ret = found->enablePCIPowerManagement(kPCIPMCSPowerStateD3);
		snAdd(len, sizeof(buf), snprintf(buf + len, sizeof(buf) - len, "D3 for sleep %s (0x%x)",
		                                 ret == kIOReturnSuccess ? "enabled" : "refused", ret));
	} else {
		snAdd(len, sizeof(buf), snprintf(buf + len, sizeof(buf) - len, "observe only (boot-arg -s0ixsatapm)"));
	}
	if (sataPort >= 0)
		snAdd(len, sizeof(buf), snprintf(buf + len, sizeof(buf) - len, "; port %d, DevSleep %s by the HBA",
		                                 sataPort, (sataCap2 & (1u << 3)) ? "supported" : "not supported"));
	else
		snAdd(len, sizeof(buf), snprintf(buf + len, sizeof(buf) - len, "; no port with a device"));
	setProperty("SATA PCI PM", buf);
	LOG("SATA %s", buf);
	sataDev = found;
	sataPmCap = pm;
	return true;
}

// PMCSR, and while the controller is in D0 the link of the observed port.
// Never touches the ports' registers in D3 (they read as all ones there).
void S0ixStandby::sataSample(uint16_t &pmcsr, uint32_t &ssts, uint32_t *devslp)
{
	pmcsr = 0xFFFF;
	ssts = 0xFFFFFFFFu;
	if (devslp) *devslp = 0xFFFFFFFFu;
	if (!sataDev) return;
	if (sataPmCap) pmcsr = sataDev->configRead16(sataPmCap + 4);
	if (!sataAbar || sataPort < 0 || (sataPmCap && (pmcsr & 3) != 0)) return;
	volatile uint32_t *port = sataAbar + (0x100 + sataPort * 0x80) / 4;
	ssts = port[0x28 / 4];
	if (devslp) *devslp = port[0x44 / 4];
}

// PMCSR is at capability + 4; bits 1:0 = power state (0 = D0, 3 = D3hot).
// Re-asserts D3hot before each Deep Idle (in case firmware brought a device
// back to D0). Devices stay in D3hot after wake: they have no driver.
void S0ixStandby::d3Enter()
{
	if (!d3Unbound || !d3Lock) return;
	IOLockLock(d3Lock);
	for (uint32_t i = 0; i < d3Count; i++) {
		UInt16 pmcsr = d3Dev[i]->configRead16(d3Cap[i] + 4);
		if ((pmcsr & 3) == 0)
			d3Dev[i]->configWrite16(d3Cap[i] + 4, (UInt16)((pmcsr & ~3) | 3));
	}
	IOLockUnlock(d3Lock);
}

void S0ixStandby::setupHdaPM()
{
	if (!hdaCgMask) return;
	if (!hdaDev) {
		OSDictionary *match = serviceMatching("IOPCIDevice");
		OSIterator *it = match ? getMatchingServices(match) : nullptr;
		OSSafeReleaseNULL(match);
		if (!it) return;
		while (OSObject *o = it->getNextObject()) {
			IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
			if (!dev || dev->getBusNumber() != 0 || dev->getDeviceNumber() != 0x1f || dev->getFunctionNumber() != 3)
				continue;
			uint32_t id = dev->configRead32(kIOPCIConfigVendorID);
			uint32_t cls = dev->configRead32(kIOPCIConfigClassCode) >> 16;
			if ((id & 0xFFFF) != 0x8086 || (cls != 0x0403 && cls != 0x0401))
				continue;
			UInt8 pm = 0;
			if (!dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) || !pm)
				continue;
			dev->retain();
			hdaDev = dev;
			hdaPmCap = pm;
			hdaDid = (uint16_t)(id >> 16);
			break;
		}
		it->release();
		if (!hdaDev) {
			setProperty("HDA PCI PM", "no Intel HDA function at 00:1f.3 found");
			return;
		}
	}
	char buf[128];
	snprintf(buf, sizeof(buf), "00:1f.3 8086:%04x: on (-s0ixhdapm, CGCTL mask 0x%08x), PGCTL 0x%08x, CGCTL 0x%08x",
	         hdaDid, hdaCgMask, hdaDev->configRead32(0x44), hdaDev->configRead32(0x48));
	setProperty("HDA PCI PM", buf);
}

void S0ixStandby::hdaSleep()
{
	hdaTouched = false;
	hdaSleepValid = false;
	if (!hdaCgMask || !hdaDev || !hdaPmCap) return;
	hdaPmSleep = hdaDev->configRead16(hdaPmCap + 4);
	if (hdaPmSleep == 0xFFFF) return;
	hdaPgSaved = hdaPgAfter = hdaDev->configRead32(0x44);
	hdaCgSaved = hdaCgAfter = hdaDev->configRead32(0x48);
	// PCI config space remains writable in D3hot: clear PGCTL.ADSPPGD (b2),
	// set PGCTL.LSRMD (b4), and restore Intel PCH CGCTL clock-gating bits.
	const uint32_t wantPg = hdaPgSet ? hdaPgValue : ((hdaPgSaved & ~(1u << 2)) | (1u << 4));
	const uint32_t wantCg = hdaCgSaved | hdaCgMask;
	if (wantPg != hdaPgSaved) hdaDev->configWrite32(0x44, wantPg);
	if (wantCg != hdaCgSaved) hdaDev->configWrite32(0x48, wantCg);
	hdaPgAfter = hdaDev->configRead32(0x44);
	hdaCgAfter = hdaDev->configRead32(0x48);
	hdaTouched = (hdaPgAfter != hdaPgSaved || hdaCgAfter != hdaCgSaved);
	hdaSleepValid = true;
}

void S0ixStandby::hdaWake()
{
	if (!hdaDev || !hdaPmCap) return;
	if (hdaTouched) {
		hdaDev->configWrite32(0x44, hdaPgSaved);
		hdaDev->configWrite32(0x48, hdaCgSaved);
		hdaTouched = false;
	}
	hdaPmWake = hdaDev->configRead16(hdaPmCap + 4);
}

// ---------------------------------------------------------------------------
// -s0ixishpm: Intel Integrated Sensor Hub (00:12.0) ISHTP suspend -> D0i3
// ---------------------------------------------------------------------------
// Without a macOS ISH driver, 00:12.0 holds ISH_PG (LPM_STATUS_1[27]) and
// ISH_REQ_STS_7 (LPM_STATUS_4[7]) awake even in PCI D3hot, blocking S0i3.0.
// Booting the ISH IPC firmware once while awake (HOST_READY + RMP2 + reset
// handshake + HBM start + query_subscribers) and sending the 20-byte ISHTP
// SYSTEM_STATE_STATUS suspend packet at sleep lets ISH autonomously enter
// D0i3 while remaining in PCI D0 (#7). Never put 00:12.0 in D3hot after D0i3.

bool S0ixStandby::ishWaitDrblClear(uint32_t maxMs)
{
	if (!ishReg) return false;
	for (uint32_t i = 0; i < maxMs; i++) {
		if ((ishReg[0x48 / 4] & 0x80000000u) == 0) return true;
		IODelay(1000);
	}
	return (ishReg[0x48 / 4] & 0x80000000u) == 0;
}

void S0ixStandby::ishSendPacket(const uint32_t *words, uint32_t nWords, uint32_t drbl)
{
	if (!ishReg) return;
	(void)ishWaitDrblClear(50);
	for (uint32_t i = 0; i < nWords; i++)
		ishReg[(0xE0 / 4) + i] = words[i];
	OSSynchronizeIO();
	ishReg[0x48 / 4] = drbl;
	(void)ishReg[0x34 / 4];
	(void)ishWaitDrblClear(50);
}

uint32_t S0ixStandby::ishPollI2h(uint32_t maxMs, bool replyReset, bool stopOnRxCmpl, bool useSleep)
{
	if (!ishReg) return 0;
	uint32_t last = 0;
	for (uint32_t i = 0; i < maxMs; i++) {
		uint32_t pisr = ishReg[0x0C / 4];
		if (pisr && pisr != 0xFFFFFFFFu) ishReg[0x0C / 4] = pisr;
		uint32_t d = ishReg[0x54 / 4];
		if (d != 0xFFFFFFFFu && (d & 0x80000000u)) {
			last = d;
			uint32_t proto = (d >> 10) & 0xFu;
			uint32_t cmd = (d >> 16) & 0xFu;
			uint32_t msg0 = ishReg[0x60 / 4];
			ishReg[0x54 / 4] = 0;
			(void)ishReg[0x34 / 4];
			if (replyReset && proto == 3u && cmd == 3u) {
				// MNG_RESET_NOTIFY from ISH FW -> reply MNG_RESET_NOTIFY_ACK (cmd=4)
				uint32_t rid = msg0 & 0xFFFFu;
				ishResetId = rid;
				ishSendPacket(&rid, 1, 0x80040C04u);
			}
			if (proto == 3u && cmd == 2u) {
				// MNG_RX_CMPL_INDICATION
				ishAckCount++;
				if (stopOnRxCmpl) return d;
			}
		}
		if (replyReset) {
			uint32_t fs = ishReg[0x34 / 4];
			if (fs != 0xFFFFFFFFu && (fs & 3u) == 3u) return last;
		}
		if (useSleep) IOSleep(2);
		else IODelay(1000);
	}
	return last;
}

void S0ixStandby::setupIshPM()
{
	if (!ishPM || ishSearched) return;
	ishSearched = true;
	OSDictionary *match = serviceMatching("IOPCIDevice");
	OSIterator *it = match ? getMatchingServices(match) : nullptr;
	OSSafeReleaseNULL(match);
	if (!it) return;
	while (OSObject *o = it->getNextObject()) {
		IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
		if (!dev || dev->getBusNumber() != 0 || dev->getDeviceNumber() != 0x12 || dev->getFunctionNumber() != 0)
			continue;
		if (dev->getClient()) continue;   // leave alone if a driver attached
		uint32_t id = dev->configRead32(kIOPCIConfigVendorID);
		if ((id & 0xFFFFu) != 0x8086u) continue;
		// Known ISH functions with the same ISHTP IPC (Linux intel-ish-ipc):
		// tested on ADL-P 51fc; TGL-LP a0fc, TGL-H 43fc, ADL-N 54fc, ADL-S/RPL-S 7af8 untested.
		uint16_t did = (uint16_t)(id >> 16);
		if (did != 0x51FC && did != 0xA0FC && did != 0x43FC && did != 0x54FC && did != 0x7AF8) {
			char nb[96];
			snprintf(nb, sizeof(nb), "00:12.0 8086:%04x: not a known ISH, left alone", did);
			setProperty("ISH PCI PM", nb);
			it->release();
			return;
		}
		UInt8 pm = 0;
		if (!dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) || !pm) continue;
		IOMemoryMap *m = dev->mapDeviceMemoryWithIndex(0);
		if (!m || m->getLength() < 0x400) { OSSafeReleaseNULL(m); continue; }
		dev->retain();
		ishDev = dev;
		ishMap = m;
		ishReg = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
		ishPmCap = pm;
		ishDid = (uint16_t)(id >> 16);
		break;
	}
	it->release();
	if (!ishDev) {
		setProperty("ISH PCI PM", "no unbound Intel ISH function at 00:12.0");
		return;
	}

	uint16_t pm = ishDev->configRead16(ishPmCap + 4);
	uint16_t cmd = ishDev->configRead16(kIOPCIConfigCommand);
	if (pm == 0xFFFFu) {
		setProperty("ISH PCI PM", "00:12.0 config unreadable");
		return;
	}
	if ((pm & 3u) != 0) {
		ishDev->configWrite16(ishPmCap + 4, (uint16_t)(pm & ~3u));
		IOSleep(15);
	}
	// Enable Mem + Bus Master + INTx Disable (0x0406) so polled init never fires an unhandled IRQ.
	if ((cmd & 0x0406u) != 0x0406u) {
		ishDev->configWrite16(kIOPCIConfigCommand, (uint16_t)(cmd | 0x0406u));
		IOSleep(2);
	}

	// Linux intel-ish-ipc ish_hw_start() + ishtp_start()
	ishResetId = 0xFFFFFFFFu;
	ishReg[0x38 / 4] = ishReg[0x38 / 4] & ~0x80u;          // PIMR: polled, no host IRQ
	ishReg[0x08 / 4] = (ishReg[0x08 / 4] & ~0x100u) | 1u;  // HOST_COMM: HOST_READY=1, clear HOST_RESET
	ishReg[0x368 / 4] = 1u;                                // ISH_RMP2_DMA_READY
	ishReg[0x48 / 4] = 0x80000000u;                        // boot/reset doorbell
	(void)ishReg[0x34 / 4];
	(void)ishWaitDrblClear(100);
	(void)ishPollI2h(600, true, false, true);              // up to ~1.2 s for MNG_RESET_NOTIFY + ILUP|ISHTP_READY

	uint32_t fs = ishReg[0x34 / 4];
	if (fs != 0xFFFFFFFFu && (fs & 3u) == 3u) {
		// ishtp_hbm_start_req (proto=1, len=8) + ishtp_query_subscribers (proto=1, len=12)
		const uint32_t hbm[2] = { 0x80040000u, 0x01000001u };
		ishSendPacket(hbm, 2, 0x80000408u);
		(void)ishPollI2h(50, false, false, true);
		const uint32_t qsub[3] = { 0x8008000Du, 0x00000003u, 0x00000000u };
		ishSendPacket(qsub, 3, 0x8000040Cu);
		(void)ishPollI2h(50, false, false, true);
		fs = ishReg[0x34 / 4];
		ishReady = (fs != 0xFFFFFFFFu && (fs & 3u) == 3u);
	}

	char buf[160];
	snprintf(buf, sizeof(buf), "00:12.0 8086:%04x: %s (-s0ixishpm, rid=0x%x, FWSTS 0x%08x, PMCSR 0x%04x)",
	         ishDid, ishReady ? "ready" : "not ready", ishResetId, fs, ishDev->configRead16(ishPmCap + 4));
	setProperty("ISH PCI PM", buf);
	LOG("ISH %s", buf);
}

void S0ixStandby::ishSleep()
{
	ishSleepValid = false;
	ishAckCount = 0;
	if (!ishPM || !ishReady || !ishDev || !ishPmCap || !ishReg) return;
	uint16_t pm = ishDev->configRead16(ishPmCap + 4);
	if (pm == 0xFFFFu) return;
	if ((pm & 3u) != 0) {
		ishDev->configWrite16(ishPmCap + 4, (uint16_t)(pm & ~3u));
		IODelay(10000);
	}
	uint16_t cmd = ishDev->configRead16(kIOPCIConfigCommand);
	if ((cmd & 0x0406u) != 0x0406u) {
		ishDev->configWrite16(kIOPCIConfigCommand, (uint16_t)(cmd | 0x0406u));
		IODelay(1000);
	}
	ishFwPre = ishReg[0x34 / 4];
	// ishtp_send_suspend: fw=13 len=16 complete=1 | cmd=2 res=0 supp=3 sts=3 (proto=1 len=20)
	const uint32_t susp[5] = { 0x8010000Du, 0x00000002u, 0x00000000u, 0x00000003u, 0x00000003u };
	ishSendPacket(susp, 5, 0x80000414u);
	(void)ishPollI2h(100, false, true, false);
	ishFwPost = ishReg[0x34 / 4];
	ishPmSleep = ishDev->configRead16(ishPmCap + 4);
	ishSleepValid = true;
}

void S0ixStandby::ishWake()
{
	if (!ishSleepValid || !ishDev || !ishPmCap || !ishReg) return;
	uint16_t pm = ishDev->configRead16(ishPmCap + 4);
	if (pm != 0xFFFFu && (pm & 3u) != 0) {
		ishDev->configWrite16(ishPmCap + 4, (uint16_t)(pm & ~3u));
		IODelay(10000);
	}
	// ishtp_send_resume: states_status = 0 (proto=1 len=20)
	const uint32_t resm[5] = { 0x8010000Du, 0x00000002u, 0x00000000u, 0x00000003u, 0x00000000u };
	ishSendPacket(resm, 5, 0x80000414u);
	(void)ishPollI2h(20, false, true, false);
}

// ---------------------------------------------------------------------------
// -s0ixsold3: AMT Serial-over-LAN (00:16.3) in D3hot for the halt
// ---------------------------------------------------------------------------
// Idea and measurements: Ivanfangsc (#13, ThinkPad X1 Carbon Gen 11, RPL-U):
// with 00:16.3 in D0 (Apple16X50Serial) SLP_S0 stayed 0; in D3hot, 99.4 %.

void S0ixStandby::setupSolPM()
{
	// One search (PCI is enumerated by the first timer run); most machines
	// have no 00:16.3 serial function at all.
	if (solDev || solSearched) return;
	solSearched = true;
	OSDictionary *match = serviceMatching("IOPCIDevice");
	OSIterator *it = match ? getMatchingServices(match) : nullptr;
	OSSafeReleaseNULL(match);
	if (!it) return;
	while (OSObject *o = it->getNextObject()) {
		IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
		if (!dev || dev->getBusNumber() != 0 || dev->getDeviceNumber() != 0x16 || dev->getFunctionNumber() != 3)
			continue;
		uint32_t id = dev->configRead32(kIOPCIConfigVendorID);
		uint32_t cls = dev->configRead32(kIOPCIConfigClassCode) >> 16;   // base class << 8 | subclass
		if ((id & 0xFFFF) != 0x8086 || (cls >> 8) != 0x07)              // simple communications (serial)
			continue;
		UInt8 pm = 0;
		if (!dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) || !pm)
			continue;
		dev->retain();
		solDev = dev;
		solPmCap = pm;
		solDid = (uint16_t)(id >> 16);
		break;
	}
	it->release();
	char buf[128];
	if (solDev)
		snprintf(buf, sizeof(buf), "00:16.3 8086:%04x: on (off with -s0ixnosold3), now D%u (PMCSR 0x%04x)",
		         solDid, solDev->configRead16(solPmCap + 4) & 3, solDev->configRead16(solPmCap + 4));
	else
		snprintf(buf, sizeof(buf), "no Intel serial (AMT SOL) function at 00:16.3");
	setProperty("SOL PCI PM", buf);
}

// ---------------------------------------------------------------------------
// -s0ixlanpm: wired Ethernet functions released for the Deep Idle halt
// ---------------------------------------------------------------------------
// Request and measurements: ethermcman (#14, Dell Latitude 5420, TGL-U): the
// enabled I219-LM kept the package at PC8 under IntelMausi (it only sets
// D3); Linux e1000e reaches PC10 with it enabled. For every PCI Ethernet
// function (class 0x0200), like Linux at suspend:
//   - a function its driver left in D0 goes to D3hot (header saved; back to
//     D0 and restored at wake, as for the AMT SOL function),
//   - bus mastering off for the halt, back on at the wake action,
//   - Intel NICs (e1000e/igb/igc family, CTRL_EXT 0x18 bit 28 DRV_LOAD):
//     DRV_LOAD cleared, i.e. the driver hands the NIC back to the firmware /
//     ME power management; set again after the wake once the driver has the
//     NIC in D0. Done only with No_Soft_Reset = 1, because CTRL_EXT is MMIO
//     and needs a short D3hot -> D0 -> D3hot.

static const uint32_t kLanCtrlExt = 0x18;
static const uint32_t kLanDrvLoad = 1u << 28;

void S0ixStandby::setupLanPM()
{
	if (lanSearched) return;
	lanSearched = true;
	OSDictionary *match = serviceMatching("IOPCIDevice");
	OSIterator *it = match ? getMatchingServices(match) : nullptr;
	OSSafeReleaseNULL(match);
	if (!it) return;
	while (OSObject *o = it->getNextObject()) {
		if (lanCount >= kMaxLan) break;
		IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, o);
		if (!dev) continue;
		uint32_t id = dev->configRead32(kIOPCIConfigVendorID);
		uint32_t cls = dev->configRead32(kIOPCIConfigClassCode) >> 16;
		if (id == 0xFFFFFFFF || cls != 0x0200) continue;               // Ethernet controller
		UInt8 pm = 0;
		if (!dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) || !pm) continue;
		LanDev &l = lan[lanCount++];
		dev->retain();
		l.dev = dev;
		l.pmCap = pm;
		l.vid = (uint16_t)id;
		l.did = (uint16_t)(id >> 16);
		l.bus = dev->getBusNumber(); l.slot = dev->getDeviceNumber(); l.fn = dev->getFunctionNumber();
		// Intel: map BAR0 (memory) for CTRL_EXT; read once to check it makes sense.
		if (l.vid == 0x8086 && !(dev->configRead32(kIOPCIConfigBaseAddress0) & 1)) {
			l.map = dev->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
			if (l.map && l.map->getLength() > kLanCtrlExt)
				l.reg = reinterpret_cast<volatile uint32_t *>(l.map->getVirtualAddress());
			if (l.reg && (dev->configRead16(pm + 4) & 3) == 0 && l.reg[kLanCtrlExt / 4] == 0xFFFFFFFF)
				l.reg = nullptr;
		}
	}
	it->release();
	char buf[400]; size_t n = 0; buf[0] = 0;
	for (uint32_t k = 0; k < lanCount && n + 1 < sizeof(buf); k++) {
		LanDev &l = lan[k];
		uint16_t pmcsr = l.dev->configRead16(l.pmCap + 4);
		snAdd(n, sizeof(buf), snprintf(buf + n, sizeof(buf) - n, "%s%02x:%02x.%x %04x:%04x D%u, No_Soft_Reset %s%s",
		      k ? "; " : "", l.bus, l.slot, l.fn, l.vid, l.did, pmcsr & 3, (pmcsr & 8) ? "yes" : "no",
		      l.reg ? ", DRV_LOAD (Intel)" : ""));
	}
	setProperty("LAN PCI PM", lanCount ? buf : "no PCI Ethernet function found");
}

void S0ixStandby::lanSleep()
{
	lanSleepValid = false;
	if (!lanPM || !lanCount) return;
	lanSleepValid = true;
	for (uint32_t k = 0; k < lanCount; k++) {
		LanDev &l = lan[k];
		l.d3Set = l.d3Done = l.bmeCleared = l.drvCleared = l.restored = false;
		l.note = "";
		l.pmSleep = l.dev->configRead16(l.pmCap + 4);
		if (l.pmSleep == 0xFFFF) { l.note = "not readable"; continue; }
		l.cmdSleep = l.dev->configRead16(kIOPCIConfigCommand);
		bool d0 = (l.pmSleep & 3) == 0;
		bool nsr = (l.pmSleep & 8) != 0;
		// Intel DRV_LOAD: MMIO, so the function must be in D0 for the write.
		if (l.reg) {
			if (!d0 && !nsr) {
				l.note = "DRV_LOAD left (no No_Soft_Reset)";
			} else {
				if (!d0) { l.dev->configWrite16(l.pmCap + 4, (uint16_t)(l.pmSleep & ~0x8003u)); IODelay(10000); }
				l.ctrlExt = l.reg[kLanCtrlExt / 4];
				if (l.ctrlExt != 0xFFFFFFFF && (l.ctrlExt & kLanDrvLoad)) {
					l.reg[kLanCtrlExt / 4] = l.ctrlExt & ~kLanDrvLoad;
					l.drvCleared = true;
				}
				if (!d0) l.dev->configWrite16(l.pmCap + 4, (uint16_t)((l.pmSleep & ~0x8003u) | 3u));
			}
		}
		// Left in D0 by its driver: to D3hot, header kept for the wake.
		if (d0) {
			for (uint32_t i = 0; i < 16; i++) l.cfg[i] = l.dev->configRead32((UInt8)(i * 4));
			l.dev->configWrite16(l.pmCap + 4, (uint16_t)((l.pmSleep & ~0x8003u) | 3u));
			l.d3Set = l.d3Done = true;
		}
		if (l.cmdSleep & kIOPCICommandBusMaster) {
			l.dev->configWrite16(kIOPCIConfigCommand, (uint16_t)(l.cmdSleep & ~kIOPCICommandBusMaster));
			l.bmeCleared = true;
		}
		l.pmHalt = l.dev->configRead16(l.pmCap + 4);
	}
}

void S0ixStandby::lanWake()
{
	if (!lanSleepValid) return;
	for (uint32_t k = 0; k < lanCount; k++) {
		LanDev &l = lan[k];
		if (l.d3Set) {
			l.dev->configWrite16(l.pmCap + 4, (uint16_t)(l.dev->configRead16(l.pmCap + 4) & ~0x8003u));
			IODelay(10000);
			bool reset = false;
			for (uint32_t i = 4; i <= 9; i++)
				if (l.dev->configRead32((UInt8)(i * 4)) != l.cfg[i]) reset = true;
			if (reset) {
				for (uint32_t i = 4; i <= 9; i++) l.dev->configWrite32((UInt8)(i * 4), l.cfg[i]);
				l.dev->configWrite32(0x3C, l.cfg[15]);
				l.restored = true;
			}
			// Command (bus master included) exactly as the driver had it.
			l.dev->configWrite16(kIOPCIConfigCommand, l.cmdSleep);
			l.d3Set = false;
		} else if (l.bmeCleared) {
			l.dev->configWrite16(kIOPCIConfigCommand,
			                     (uint16_t)(l.dev->configRead16(kIOPCIConfigCommand) | kIOPCICommandBusMaster));
		}
		l.drvRestore = l.drvCleared;
	}
}

// After the wake (publish timer): drivers have their NICs in D0 again.
void S0ixStandby::lanLate()
{
	if (!lanPM || !lanCount || !lanSleepValid) return;
	char buf[480]; size_t n = 0; buf[0] = 0;
	for (uint32_t k = 0; k < lanCount && n + 1 < sizeof(buf); k++) {
		LanDev &l = lan[k];
		const char *drv = "";
		if (l.drvRestore && l.reg) {
			uint16_t pm = l.dev->configRead16(l.pmCap + 4);
			uint32_t v = (pm & 3) == 0 ? l.reg[kLanCtrlExt / 4] : 0xFFFFFFFF;
			if (v == 0xFFFFFFFF) drv = ", DRV_LOAD NOT restored (not in D0)";
			else if (v & kLanDrvLoad) { drv = ", DRV_LOAD set again by the driver"; l.drvRestore = false; }
			else { l.reg[kLanCtrlExt / 4] = v | kLanDrvLoad; drv = ", DRV_LOAD restored"; l.drvRestore = false; }
		}
		snAdd(n, sizeof(buf), snprintf(buf + n, sizeof(buf) - n,
		      "%s%02x:%02x.%x: D%u at the sleep action, D%u during the halt%s%s%s%s%s%s%s",
		      k ? "; " : "", l.bus, l.slot, l.fn, l.pmSleep & 3, l.pmHalt & 3,
		      l.d3Done ? " (D3hot set by S0ixStandby)" : "", l.bmeCleared ? ", bus master off" : "",
		      l.drvCleared ? ", DRV_LOAD cleared" : "", drv,
		      l.restored ? ", header restored after D0" : "",
		      l.note && l.note[0] ? ", " : "", l.note ? l.note : ""));
	}
	setProperty("LAN PCI power state", buf);
}

void S0ixStandby::solSleep()
{
	solTouched = false;
	solSleepValid = false;
	solRestored = false;
	if (!solPM || !solDev || !solPmCap) return;
	solPmBefore = solDev->configRead16(solPmCap + 4);
	if (solPmBefore == 0xFFFF) return;
	if ((solPmBefore & 3) == 0) {
		// Keep the header: if the function has No_Soft_Reset = 0, D3hot -> D0
		// resets it and its driver would find the BARs gone.
		for (uint32_t i = 0; i < 16; i++) solCfg[i] = solDev->configRead32((UInt8)(i * 4));
		// D3hot; bit 15 (PME_Status) is write-1-to-clear, so write it as 0.
		solDev->configWrite16(solPmCap + 4, (uint16_t)((solPmBefore & ~0x8003u) | 3u));
		solTouched = true;
	}
	solPmHalt = solDev->configRead16(solPmCap + 4);
	solSleepValid = true;
}

void S0ixStandby::solWake()
{
	if (!solDev || !solPmCap) return;
	if (solTouched) {
		solDev->configWrite16(solPmCap + 4, (uint16_t)(solDev->configRead16(solPmCap + 4) & ~0x8003u));
		IODelay(10000);   // PCI PM: 10 ms from D3hot to D0
		// Restore BARs, interrupt line and command if the function was reset.
		bool reset = false;
		for (uint32_t i = 4; i <= 9; i++)
			if (solDev->configRead32((UInt8)(i * 4)) != solCfg[i]) reset = true;
		if (reset) {
			for (uint32_t i = 4; i <= 9; i++) solDev->configWrite32((UInt8)(i * 4), solCfg[i]);
			solDev->configWrite32(0x3C, solCfg[15]);
			solDev->configWrite16(0x04, (uint16_t)solCfg[1]);
			solRestored = true;
		}
		solTouched = false;
	}
	solPmWake = solDev->configRead16(solPmCap + 4);
}


// ---------------------------------------------------------------------------
// Sleep / wake
// ---------------------------------------------------------------------------

void S0ixStandby::readHalt(uint64_t *out)
{
	out[0] = rdmsr(kMsrCoreC6);
	out[1] = rdmsr(kMsrCoreC7);
	readCStates(out + 2);
}

void S0ixStandby::readCStates(uint64_t *out)
{
	for (uint32_t i = 0; i < kCStateCount; i++)
		out[i] = (cstateMask & (1U << i)) ? rdmsr(kCStates[i].msr) : 0;
}

IOReturn S0ixStandby::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                           void *param1, void *param2, void *param3, void *param4)
{
	if (functionName) {
		if (functionName->isEqualTo("IOPlatformSleepAction")) { onSleep(); return kIOReturnSuccess; }
		if (functionName->isEqualTo("IOPlatformWakeAction"))  { onWake();  return kIOReturnSuccess; }
		// Interrupts are disabled in these two: MSR reads only, no locks/logging.
		if (functionName->isEqualTo("IOPlatformQuiesceAction")) {
			trace(kTraceQuiesce);
			if (rtcBlocked) outw(pm1EnPort, (uint16_t)(inw(pm1EnPort) & ~kPm1RtcEn));
			if (pm1EnPort) {
				pm1EnAtHalt = inw(pm1EnPort);
				pwrbtnArmed = false;
				if (pwrbtnWake && !(pm1EnAtHalt & kPm1PwrbtnEn)) {
					// Clear a stale PWRBTN_STS first (write 1), or the SCI would
					// wake the CPU at once; restored at the active action.
					if (pm1StsPort) outw(pm1StsPort, kPm1PwrbtnEn);
					outw(pm1EnPort, (uint16_t)(pm1EnAtHalt | kPm1PwrbtnEn));
					pwrbtnArmed = true;
				}
			}
			if (ecArm) {
				// Last thing before the halt: macOS has set up its wake GPEs.
				uint16_t p = (uint16_t)(gpe0EnPort + ecGpe / 8);
				uint8_t m = (uint8_t)(1u << (ecGpe % 8)), v = inb(p);
				ecEnAtHalt = (v & m) ? 1 : 0;
				if (!(v & m)) { outb(p, (uint8_t)(v | m)); ecArmed = true; }
			} else if (gpe0EnPort && ecGpe != 0xFFFFFFFF) {
				ecEnAtHalt = (inb((uint16_t)(gpe0EnPort + ecGpe / 8)) >> (ecGpe % 8)) & 1;
			}
			if (cstateMask) { readHalt(haltAtQuiesce); tscAtQuiesce = rdtsc(); haltValid = false; }
			if (pmcDump && counterPage) {
				for (uint32_t i = 0; i < 1024; i++) pmcAtHalt[i] = counterPage[i];
				pmcHaltValid = true;
			}
			if (gatingPtr) {
				for (uint32_t i = 0; i < (gatingBytes + 3) / 4; i++) gatingAtHalt[i] = gatingPtr[i];
				gatingValid = true;
			}
			return kIOReturnSuccess;
		}
		if (functionName->isEqualTo("IOPlatformActiveAction")) {
			trace(kTraceActive);
			// Right after the halt: the PMC's latched LPM status (latched at
			// package C10 entry by default) shows the state during the sleep.
			if (cstateMask && tscAtQuiesce) { readHalt(haltAtActive); tscAtActive = rdtsc(); haltValid = true; }
			if (pm1EnPort) {
				pm1EnAtWake = inw(pm1EnPort);
				// Put PWRBTN_EN back as macOS had it.
				if (pwrbtnArmed) outw(pm1EnPort, (uint16_t)(pm1EnAtWake & ~kPm1PwrbtnEn));
			}
			if (gpe0StsPort) {
				// What woke the CPU: status bits are still set here (cleared later by ACPI).
				pm1StsAtWake = pm1StsPort ? inw(pm1StsPort) : 0;

				for (uint32_t i = 0; i < gpe0Half && i < sizeof(gpe0StsAtWake); i++) {
					gpe0StsAtWake[i] = inb((uint16_t)(gpe0StsPort + i));
					gpe0EnAtWake[i] = inb((uint16_t)(gpe0EnPort + i));
				}
				wakeInfoValid = true;
			}
			if (pmcDump && counterPage && pmcHaltValid) {
				for (uint32_t i = 0; i < 1024; i++) pmcAtActive[i] = counterPage[i];
				pmcActiveValid = true;
			}
			return kIOReturnSuccess;
		}
	}
	return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// ---------------------------------------------------------------------------
// -s0ixacnortc: no RTC (alarm) wakes from Deep Idle while on AC
// ---------------------------------------------------------------------------
// On AC macOS schedules a maintenance dark wake every ~5 min (battery
// management); on some machines one of those re-sleeps eventually hangs
// (FINDINGS §12). RTC alarms reach the CPU only through the ACPI fixed event
// RTC_EN (PM1_EN bit 10). Clearing it at the Deep Idle sleep action, and
// restoring it first thing at wake, lets the alarm be programmed but never
// wake the machine; power button, lid and other GPEs are unaffected.

// ---------------------------------------------------------------------------
// HPET standing comparator-match fix (Intel PCH S0i2.0 / SLP_S0)
// ---------------------------------------------------------------------------
// On macOS, AppleHPET disables the HPET (GEN_CONF bit 0 = 0), zeroes MAIN_CNT
// (0xF0), and leaves timer comparators T0..T3 (0x108/0x128/0x148/0x168) at 0
// with INT_ENB_CNF = 0. On Alder Lake-P (and likely Tiger Lake / Raptor Lake),
// that standing MAIN_CNT == CMP == 0 match holds PWRM+0x1C6C bit 19 low and
// stalls the PMC in the pre-S0i2.0 wait (PWRM+0x140C) even at PC10 = 99%.
// Setting any matching disabled comparator to 0xFFFFFFFF (matching Linux's
// unused comparators) while leaving GEN_CONF and MAIN_CNT untouched clears it.

uint32_t S0ixStandby::hpetClearMatches(uint32_t *outMask, bool write)
{
	if (outMask) *outMask = 0;
	if (!hpetReg) return 0;
	uint32_t gcap = hpetReg[0];
	uint32_t ntim = ((gcap >> 8) & 0x1Fu) + 1u;
	if (ntim > 32u) ntim = 32u;
	uint32_t conf = hpetReg[0x10 / 4];
	if (conf & 1u) return 0; // HPET running; do not touch active timers
	uint32_t cntLo = hpetReg[0xF0 / 4];
	uint32_t cntHi = hpetReg[0xF4 / 4];
	uint32_t repl  = (cntLo == 0xFFFFFFFFu) ? 0xFFFFFFFEu : 0xFFFFFFFFu;
	uint32_t fixed = 0, mask = 0;
	for (uint32_t t = 0; t < ntim; t++) {
		uint32_t base = (0x100u + t * 0x20u) / 4u;
		if ((base + 3u) >= 256u) break;
		uint32_t cfg = hpetReg[base];
		if (cfg & (1u << 2)) continue; // INT_ENB_CNF set; leave enabled timer alone
		bool is64 = ((cfg & (1u << 5)) != 0) && ((cfg & (1u << 8)) == 0);
		uint32_t cmpLo = hpetReg[base + 2u];
		uint32_t cmpHi = is64 ? hpetReg[base + 3u] : 0u;
		if (cmpLo == cntLo && (!is64 || cmpHi == cntHi)) {
			mask |= (1u << t);
			if (!write) continue;
			hpetReg[base + 2u] = repl;
			if (is64) hpetReg[base + 3u] = 0xFFFFFFFFu;
			fixed++;
		}
	}
	if (fixed) {
		OSSynchronizeIO();
		hpetFixCount += fixed;
		hpetFixMask |= mask;
	}
	if (outMask) *outMask = mask;
	return fixed;
}

void S0ixStandby::setupHpetFix()
{
	// On by default since 0.5.15 (SLP_S0 confirmed on TGL-U, ADL-P, RPL-U).
	// With -s0ixnohpetfix the HPET is only read, so s0ix-status.sh still
	// shows whether the standing match is there.
	hpetFixEnabled = !bootArg("-s0ixnohpetfix");
	uint64_t addr = 0;
	const OSData *tbl = nullptr;
	if (IOACPIPlatformExpert *acpi = OSDynamicCast(IOACPIPlatformExpert, getPlatform()))
		tbl = ACPITableAccess::get(acpi, "HPET", 0);
	if (!tbl && getPlatform())
		if (OSDictionary *tables = OSDynamicCast(OSDictionary, getPlatform()->getProperty("ACPI Tables")))
			tbl = OSDynamicCast(OSData, tables->getObject("HPET"));
	if (tbl && tbl->getLength() >= 52) {
		const uint8_t *p = static_cast<const uint8_t *>(tbl->getBytesNoCopy());
		if (p[40] == 0) addr = OSReadLittleInt64(p, 44); // ACPI GAS: SystemMemory
	}
	if (!addr) addr = 0xFED00000ULL;
	if (IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(addr, 0x1000, kIODirectionInOut)) {
		hpetMap = md->map(kIOMapInhibitCache);
		md->release();
		if (hpetMap) {
			hpetReg = reinterpret_cast<volatile uint32_t *>(hpetMap->getVirtualAddress());
			uint32_t cap0 = hpetReg[0], cap1 = hpetReg[1];
			if (cap0 == 0xFFFFFFFFu || cap1 == 0xFFFFFFFFu || (cap0 & 0xFFu) == 0) {
				hpetReg = nullptr;
				OSSafeReleaseNULL(hpetMap);
			}
		}
	}
	if (!hpetReg) {
		setProperty("HPET comparator fix", "unavailable (no valid HPET MMIO)");
		return;
	}
	hpetAddr = addr;
	uint32_t mask = 0;
	hpetClearMatches(&mask, hpetFixEnabled);
	publishHpet(mask);
	LOG("HPET at 0x%llx: CONF 0x%x, CNT 0x%x, standing match mask 0x%x, fix %s",
	    (unsigned long long)hpetAddr, hpetReg[0x10 / 4], hpetReg[0xF0 / 4], mask, hpetFixEnabled ? "on" : "off");
}

// "HPET comparator fix": the HPET state now and what the fix has done.
// mask = disabled timers whose comparator equals the stopped main counter.
void S0ixStandby::publishHpet(uint32_t mask)
{
	if (!hpetReg) return;
	uint32_t conf = hpetReg[0x10 / 4], cnt = hpetReg[0xF0 / 4];
	char buf[240];
	if (hpetFixEnabled)
		snprintf(buf, sizeof(buf), "on: HPET 0x%llx CONF 0x%x CNT 0x%x; cleared %u comparator(s) so far (timers 0x%x)",
		         (unsigned long long)hpetAddr, conf, cnt, hpetFixCount, hpetFixMask);
	else if (conf & 1u)
		snprintf(buf, sizeof(buf), "off: HPET 0x%llx running (CONF 0x%x), no standing match", (unsigned long long)hpetAddr, conf);
	else if (mask)
		snprintf(buf, sizeof(buf), "off: HPET 0x%llx stopped (CONF 0x%x, CNT 0x%x) with comparator == counter on timers 0x%x; "
		         "this can keep SLP_S0 at 0 (fix off by -s0ixnohpetfix)", (unsigned long long)hpetAddr, conf, cnt, mask);
	else
		snprintf(buf, sizeof(buf), "off: HPET 0x%llx stopped (CONF 0x%x, CNT 0x%x), no standing match", (unsigned long long)hpetAddr, conf, cnt);
	setProperty("HPET comparator fix", buf);
}

bool S0ixStandby::setupRtcBlock()
{
	const OSData *fadt = nullptr;
	if (IOACPIPlatformExpert *acpi = OSDynamicCast(IOACPIPlatformExpert, getPlatform()))
		fadt = ACPITableAccess::get(acpi, "FACP", 0);
	if (!fadt && getPlatform())
		if (OSDictionary *tables = OSDynamicCast(OSDictionary, getPlatform()->getProperty("ACPI Tables")))
			fadt = OSDynamicCast(OSData, tables->getObject("FACP"));
	if (!fadt || fadt->getLength() < 89) {
		setProperty("AC RTC wake block", "unavailable: no FADT");
		return false;
	}
	const uint8_t *f = static_cast<const uint8_t *>(fadt->getBytesNoCopy());
	uint32_t len = fadt->getLength();
	uint64_t base = OSReadLittleInt32(f, 56);                 // PM1a_EVT_BLK
	uint8_t evtLen = f[88];                                     // PM1_EVT_LEN
	if (len >= 160 && f[148] == 1 && OSReadLittleInt64(f, 152))  // X_PM1a_EVT_BLK, SystemIO
		base = OSReadLittleInt64(f, 152);
	uint64_t port = base + evtLen / 2;
	char buf[96];
	if (!base || evtLen < 4 || port > 0xFFFE) {
		snprintf(buf, sizeof(buf), "unavailable: PM1a event block 0x%llx, length %u",
		         (unsigned long long)base, evtLen);
		setProperty("AC RTC wake block", buf);
		return false;
	}
	pm1EnPort = (uint16_t)port;
	snprintf(buf, sizeof(buf), "armed: PM1_EN at I/O 0x%x (RTC_EN now %s)", pm1EnPort,
	         (inw(pm1EnPort) & kPm1RtcEn) ? "set" : "clear");
	setProperty("AC RTC wake block", buf);
	LOG("AC RTC wake block %s", buf);
	return true;
}

void S0ixStandby::trace(uint8_t stage)
{
	if (traceByte) cmosRamWrite(traceByte, stage);
}

void S0ixStandby::traceSetup()
{
	uint32_t idx = 0;
	if (!PE_parse_boot_argn("s0ixtrace", &idx, sizeof(idx))) {
		setProperty("Sleep trace", "off (boot-arg s0ixtrace=0xNN, see docs/SLEEP-TRACE.md)");
		return;
	}

	// Read-only: which candidate bytes read 0x00, to choose one that's free.
	{
		char z[400]; size_t n = 0; z[0] = 0;
		for (uint32_t i = 0x80; i <= 0xFF; ) {
			if (cmosRamRead((uint8_t)i) != 0) { i++; continue; }
			uint32_t j = i;
			while (j + 1 <= 0xFF && cmosRamRead((uint8_t)(j + 1)) == 0) j++;
			int r = (j > i) ? snprintf(z + n, sizeof(z) - n, "%s0x%02x-0x%02x", n ? " " : "", i, j)
			                : snprintf(z + n, sizeof(z) - n, "%s0x%02x", n ? " " : "", i);
			if (r > 0) n = (size_t)r < sizeof(z) - n ? n + (size_t)r : sizeof(z) - 1;
			i = j + 1;
		}
		setProperty("CMOS bytes reading 0x00", n ? z : "none");
	}

	char buf[240];
	// The standard bank is where firmware keeps its checksummed settings
	// (an HP EliteBook 840 G8 reported a CMOS checksum error and reset its
	// settings after byte 0x60 was written), so it needs -s0ixtraceforce.
	bool force = bootArg("-s0ixtraceforce");
	if (idx < 0x38 || idx > 0xFF || (idx < 0x80 && !force)) {
		snprintf(buf, sizeof(buf), idx < 0x38 || idx > 0xFF
		         ? "refused: CMOS byte 0x%x (allowed 0x80-0xFF)"
		         : "refused: CMOS byte 0x%x is in the standard bank, which firmware checksums; use 0x80-0xFF", idx);
		setProperty("Sleep trace", buf);
		LOG("sleep trace %s", buf);
		return;
	}

	// s0ixtraceset=0xVV: write one value (e.g. to restore what the byte held)
	// and leave tracing off.
	uint32_t setv = 0;
	if (PE_parse_boot_argn("s0ixtraceset", &setv, sizeof(setv)) && setv <= 0xFF) {
		cmosRamWrite((uint8_t)idx, (uint8_t)setv);
		snprintf(buf, sizeof(buf), "off: wrote 0x%02x to CMOS 0x%02x (s0ixtraceset), read back 0x%02x",
		         setv, idx, cmosRamRead((uint8_t)idx));
		setProperty("Sleep trace", buf);
		LOG("sleep trace %s", buf);
		return;
	}

	static const char *const kStage[] = {
		"booted, no sleep since", "sleep action started", "_DSM entry returned",
		"sleep action finished", "last step before the Deep Idle halt",
		"back from the halt", "wake action started", "wake action finished",
		"wake completed",
	};
	uint8_t prev = cmosRamRead((uint8_t)idx);
	bool ours = prev >= kTraceBoot && prev <= kTraceDone;
	if (!ours && prev != 0 && !force) {
		snprintf(buf, sizeof(buf), "refused: CMOS 0x%02x holds 0x%02x, probably used by the firmware; "
		         "pick a byte that reads 0x00 (see CMOS bytes reading 0x00)", idx, prev);
		setProperty("Sleep trace", buf);
		LOG("sleep trace %s", buf);
		return;
	}
	if (ours)
		snprintf(buf, sizeof(buf), "CMOS 0x%02x: previous boot reached 0x%02x (%s)",
		         idx, prev, kStage[prev - kTraceBoot]);
	else
		snprintf(buf, sizeof(buf), "CMOS 0x%02x: no trace from the previous boot (byte was 0x%02x)", idx, prev);
	traceByte = (uint8_t)idx;
	trace(kTraceBoot);
	// Read back at once: tells a byte the chipset ignores (extended bank
	// disabled or locked) apart from one the firmware clears at boot.
	uint8_t back = cmosRamRead(traceByte);
	size_t n = strlen(buf);
	if (back == kTraceBoot)
		snprintf(buf + n, sizeof(buf) - n, "; write check ok");
	else
		snprintf(buf + n, sizeof(buf) - n, "; write check FAILED (wrote 0xa0, read 0x%02x): "
		         "the extended CMOS bank looks disabled or locked on this machine", back);
	setProperty("Sleep trace", buf);
	LOG("sleep trace %s", buf);
}

// FADT event blocks and the EC's GPE: lets every sleep report what woke it
// (read-only), and -s0ixecwake keep the EC GPE armed during Deep Idle.
void S0ixStandby::setupWakeInfo()
{
	const OSData *fadt = nullptr;
	if (IOACPIPlatformExpert *acpi = OSDynamicCast(IOACPIPlatformExpert, getPlatform()))
		fadt = ACPITableAccess::get(acpi, "FACP", 0);
	if (!fadt && getPlatform())
		if (OSDictionary *tables = OSDynamicCast(OSDictionary, getPlatform()->getProperty("ACPI Tables")))
			fadt = OSDynamicCast(OSData, tables->getObject("FACP"));
	if (!fadt || fadt->getLength() < 93) {
		setProperty("EC wake", "unavailable: no FADT");
		return;
	}
	const uint8_t *f = static_cast<const uint8_t *>(fadt->getBytesNoCopy());
	uint32_t len = fadt->getLength();
	uint64_t pm1 = OSReadLittleInt32(f, 56);                     // PM1a_EVT_BLK
	if (len >= 160 && f[148] == 1 && OSReadLittleInt64(f, 152))   // X_PM1a_EVT_BLK, SystemIO
		pm1 = OSReadLittleInt64(f, 152);
	uint64_t gpe = OSReadLittleInt32(f, 80);                     // GPE0_BLK
	uint8_t gpeLen = f[92];                                       // GPE0_BLK_LEN
	if (len >= 232 && f[220] == 1 && OSReadLittleInt64(f, 224))   // X_GPE0_BLK, SystemIO
		gpe = OSReadLittleInt64(f, 224);
	if (pm1 && pm1 < 0xFFFF) pm1StsPort = (uint16_t)pm1;
	// PM1_EN is the second half of the PM1a event block (also set up by
	// setupRtcBlock for -s0ixacnortc; the same port either way).
	if (pm1 && f[88] >= 4 && pm1 + f[88] / 2 <= 0xFFFE && !pm1EnPort) pm1EnPort = (uint16_t)(pm1 + f[88] / 2);
	if (len >= 116) {
		fadtFlags = OSReadLittleInt32(f, 112);
		fadtFlagsValid = true;
		// FADT flag 4 PWR_BUTTON: 0 = fixed-feature button (PM1 PWRBTN_STS/EN),
		// 1 = control-method button (a PNP0C0C device that wakes through its _PRW GPE).
		char pb[200];
		snprintf(pb, sizeof(pb), "%s; FADT flags 0x%08x (LOW_POWER_S0_IDLE %s)",
		         (fadtFlags & (1u << 4)) ? "control method (PNP0C0C device, wakes through its _PRW GPE)"
		                                 : "fixed feature (PM1 PWRBTN_EN arms the wake)",
		         fadtFlags, (fadtFlags & (1u << 21)) ? "yes" : "no");
		setProperty("Power button", pb);
	}
	pwrbtnWake = bootArg("-s0ixpwrbtnwake");
	if (gpe && gpe + gpeLen <= 0xFFFF && gpeLen >= 2 && !(gpeLen & 1)) {
		gpe0StsPort = (uint16_t)gpe;
		gpe0Half = gpeLen / 2;
		gpe0EnPort = (uint16_t)(gpe + gpe0Half);
	}

	findEcGpe();

	publishEcWake();
}

// The EC's GPE number: s0ixecgpe=N overrides; otherwise _GPE of the PNP0C09
// device, searched in the ACPI plane (the EC nub isn't always registered yet,
// or at all). An integer is a GPE0 bit; a package means a GPE block device.
void S0ixStandby::findEcGpe()
{
	uint32_t forced = 0;
	if (PE_parse_boot_argn("s0ixecgpe", &forced, sizeof(forced)) && forced < 0x100) {
		ecGpe = forced;
		ecGpeFrom = "s0ixecgpe";
		return;
	}
	OSString *hid = OSString::withCString("PNP0C09");
	if (!hid) return;
	const IORegistryPlane *plane = IORegistryEntry::getPlane("IOACPIPlane");
	if (!plane) { hid->release(); return; }
	if (IORegistryIterator *it = IORegistryIterator::iterateOver(plane, kIORegistryIterateRecursively)) {
		while (IORegistryEntry *e = it->getNextObject()) {
			IOACPIPlatformDevice *ec = OSDynamicCast(IOACPIPlatformDevice, e);
			if (!ec || !ec->compareName(hid, nullptr)) continue;
			UInt32 v = 0;
			if (ec->evaluateInteger("_GPE", &v) == kIOReturnSuccess) {
				ecGpe = v;
				ecGpeFrom = ec->getName();
				break;
			}
		}
		it->release();
	}
	hid->release();
}

void S0ixStandby::publishEcWake()
{
	char buf[160];
	if (!gpe0StsPort || ecGpe == 0xFFFFFFFF || ecGpe / 8 >= gpe0Half) {
		snprintf(buf, sizeof(buf), "unavailable: GPE0 block 0x%x length %u, EC _GPE %s",
		         gpe0StsPort, gpe0Half * 2u,
		         ecGpe == 0xFFFFFFFF ? "not found (set s0ixecgpe=0xNN)" : "outside GPE0");
		if (ecGpe != 0xFFFFFFFF && ecGpe / 8 >= gpe0Half) ecGpe = 0xFFFFFFFF;
	} else {
		snprintf(buf, sizeof(buf), "%s: EC GPE 0x%x (%s), enable at I/O 0x%x bit %u",
		         ecWake ? "armed during Deep Idle (-s0ixecwake)" : "off (boot-arg -s0ixecwake)",
		         ecGpe, ecGpeFrom ? ecGpeFrom : "?", gpe0EnPort + ecGpe / 8, ecGpe % 8);
	}
	setProperty("EC wake", buf);
	LOG("EC wake %s", buf);
}

void S0ixStandby::publishWakeInfo()
{
	if (!gpe0StsPort) return;
	if (!wakeInfoValid) {
		setProperty("Last wake source", "not recorded (not a Deep Idle halt)");
		return;
	}
	char buf[192]; size_t n = 0; buf[0] = 0;
	if (pm1StsAtWake & (1u << 8))  snAdd(n, sizeof(buf), snprintf(buf + n, sizeof(buf) - n, "%sPWRBTN", n ? ", " : ""));
	if (pm1StsAtWake & (1u << 10)) snAdd(n, sizeof(buf), snprintf(buf + n, sizeof(buf) - n, "%sRTC", n ? ", " : ""));
	for (uint32_t i = 0; i < gpe0Half && i < sizeof(gpe0StsAtWake) && n + 1 < sizeof(buf); i++)
		for (uint32_t b = 0; b < 8 && n + 1 < sizeof(buf); b++)
			if (gpe0StsAtWake[i] & (1u << b)) {
				uint32_t g = i * 8 + b;
				snAdd(n, sizeof(buf), snprintf(buf + n, sizeof(buf) - n, "%sGPE 0x%x%s", n ? ", " : "", g,
				                              g == ecGpe ? " (EC)" : ""));
			}
	if (!n) snprintf(buf, sizeof(buf), "none latched (PM1_STS 0x%04x)", pm1StsAtWake);
	setProperty("Last wake source", buf);

	if (pm1EnPort) {
		snprintf(buf, sizeof(buf), "0x%04x at the halt (PWRBTN_EN %s, RTC_EN %s, SLPBTN_EN %s), 0x%04x after%s",
		         pm1EnAtHalt, (pm1EnAtHalt & kPm1PwrbtnEn) ? "on" : "OFF", (pm1EnAtHalt & kPm1RtcEn) ? "on" : "off",
		         (pm1EnAtHalt & (1u << 9)) ? "on" : "off", pm1EnAtWake,
		         pwrbtnArmed ? "; PWRBTN_EN set by -s0ixpwrbtnwake" : "");
		setProperty("PM1_EN during halt", buf);
	}

	// GPE0_EN as it was during the halt (read before ACPI touches it at wake).
	// macOS arms the wake GPEs from the devices' _PRW; a bit set by hand at the
	// quiesce action may not survive until the halt.
	n = 0; buf[0] = 0;
	for (uint32_t i = 0; i < gpe0Half && i < sizeof(gpe0EnAtWake) && n + 1 < sizeof(buf); i++)
		for (uint32_t b = 0; b < 8 && n + 1 < sizeof(buf); b++)
			if (gpe0EnAtWake[i] & (1u << b)) {
				uint32_t g = i * 8 + b;
				snAdd(n, sizeof(buf), snprintf(buf + n, sizeof(buf) - n, "%sGPE 0x%x%s", n ? ", " : "", g,
				                              g == ecGpe ? " (EC)" : ""));
			}
	if (!n) snprintf(buf, sizeof(buf), "none");
	setProperty("Wake GPEs armed during halt", buf);
	if (ecGpe != 0xFFFFFFFF) {
		snprintf(buf, sizeof(buf), "%s by macOS%s", ecEnAtHalt ? "enabled" : "disabled",
		         ecWake && !ecEnAtHalt ? ", armed by -s0ixecwake" : "");
		setProperty("EC GPE at last halt", buf);
		setProperty("EC wakes", (unsigned long long)ecWakeCount, 32);
	}
}

// Power source state for the sleep action, which must not touch the registry.
void S0ixStandby::updateAC()
{
	bool ac = false;
	if (OSDictionary *match = serviceMatching("IOPMPowerSource")) {
		if (OSIterator *it = getMatchingServices(match)) {
			while (OSObject *o = it->getNextObject())
				if (IOService *ps = OSDynamicCast(IOService, o))
					if (OSBoolean *b = OSDynamicCast(OSBoolean, ps->getProperty("ExternalConnected")))
						if (b->isTrue()) ac = true;
			it->release();
		}
		match->release();
	}
	onAC = ac;
}

void S0ixStandby::acTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
	if (S0ixStandby *self = OSDynamicCast(S0ixStandby, owner)) {
		self->updateAC();
		sender->setTimeoutMS(10000);
	}
}

static bool psBool(IOService *ps, const char *key, bool &out)
{
	OSBoolean *b = OSDynamicCast(OSBoolean, ps->getProperty(key));
	if (!b) return false;
	out = b->isTrue();
	return true;
}

static bool psNum(IOService *ps, const char *key, uint64_t &out)
{
	OSNumber *n = OSDynamicCast(OSNumber, ps->getProperty(key));
	if (!n) return false;
	out = n->unsigned64BitValue();
	return true;
}

// Detects an AC-connected battery that the EC stopped charging just short of
// its last full charge: macOS then sees "not charging, not full, no reason"
// and powerd/PowerUIAgent schedule dark wakes every few minutes
// (docs/BATTERY-FULL.md). Read-only.
void S0ixStandby::battCheck()
{
	enum { kNone, kBattery, kCharging, kFull, kNotFull, kStuck };
	uint8_t state = kNone;
	uint64_t cur = 0, max = 0;
	if (OSDictionary *match = serviceMatching("IOPMPowerSource")) {
		if (OSIterator *it = getMatchingServices(match)) {
			while (OSObject *o = it->getNextObject()) {
				IOService *ps = OSDynamicCast(IOService, o);
				bool ext = false, chg = false, full = false;
				if (!ps || !psBool(ps, "ExternalConnected", ext)) continue;
				if (!psNum(ps, "CurrentCapacity", cur) || !psNum(ps, "MaxCapacity", max) || !max) continue;
				psBool(ps, "IsCharging", chg);
				psBool(ps, "FullyCharged", full);
				if (!ext) state = kBattery;
				else if (chg) state = kCharging;
				else if (full) state = kFull;
				else if (cur < max && cur * 100 >= max * 97) state = kStuck;
				else state = kNotFull;
				break;
			}
			it->release();
		}
		match->release();
	}

	char buf[192];
	switch (state) {
	case kNone:     snprintf(buf, sizeof(buf), "no battery"); break;
	case kBattery:  snprintf(buf, sizeof(buf), "ok: on battery"); break;
	case kCharging: snprintf(buf, sizeof(buf), "ok: on AC, charging"); break;
	case kFull:     snprintf(buf, sizeof(buf), "ok: on AC, fully charged"); break;
	case kNotFull:  snprintf(buf, sizeof(buf), "on AC, not charging (%llu/%llu)", cur, max); break;
	default:
		snprintf(buf, sizeof(buf), "stuck: on AC, not charging, %llu/%llu, FullyCharged No: "
		         "macOS dark-wakes every few minutes (see docs/BATTERY-FULL.md)", cur, max);
		break;
	}
	setProperty("Battery full state", buf);
	if (state != battState && (state == kStuck || battState == kStuck))
		LOG("battery full state: %s", buf);
	battState = state;
}

void S0ixStandby::battTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
	if (S0ixStandby *self = OSDynamicCast(S0ixStandby, owner)) {
		self->battCheck();
		if (self->gpe0EnPort && self->ecGpe != 0xFFFFFFFF) {
			bool on = (inb((uint16_t)(self->gpe0EnPort + self->ecGpe / 8)) >> (self->ecGpe % 8)) & 1;
			self->setProperty("EC GPE now", on ? "enabled" : "DISABLED (EC events not handled)");
			if (!on && self->ecGpeWasOn) LOG("EC GPE 0x%x is disabled while awake", self->ecGpe);
			self->ecGpeWasOn = on;
		}
		if (self->gpe0StsPort && self->ecGpe == 0xFFFFFFFF && self->ecTries < 10) {
			self->ecTries++;
			self->findEcGpe();
			if (self->ecGpe != 0xFFFFFFFF) self->publishEcWake();
		}
		if (self->hdaCgMask) self->setupHdaPM();
		if (self->ishPM) self->setupIshPM();
		if (self->solPM) self->setupSolPM();
		if (self->lanPM) self->setupLanPM();
		self->publishLog();
		sender->setTimeoutMS(60000);
	}
}

void S0ixStandby::onSleep()
{
	lastSleepType = 0;
	if (IOPMrootDomain *root = getPMRootDomain())
		if (OSNumber *n = OSDynamicCast(OSNumber, root->getProperty("IOPMSystemSleepType")))
			lastSleepType = n->unsigned32BitValue();
	trace(kTraceSleepStart);

	counterAtSleep = 0;
	readCounter(counterAtSleep);
	timeAtSleep = mach_absolute_time();
	if (cstateMask) { readCStates(csAtSleep); tscAtSleep = rdtsc(); e2AtSleep = rdmsr(kMsrPkgCstConfig); }

	if (lastSleepType == kSleepTypeDeepIdle)
		d3Enter();
	if (gpuMMIO) {
		gpuSkipForDriver = gpuReset && !gpuResetForced && gpuDriverKeepsState();
		gpuSleep();
		dispCapture(dispAtSleep, nullptr);
		if (refclkWA) refclkSleep();
	}
	// Drivers (and IOPCIFamily's D3 transition) are done by now.
	wifiPmcsrSleep = wifiDev ? wifiDev->configRead16(wifiPmCap + 4) : 0xFFFF;
	sataSample(sataPmcsrSleep, sataSstsSleep, &sataDevslpSleep);
	if (lastSleepType == kSleepTypeDeepIdle) hdaSleep();
	if (lastSleepType == kSleepTypeDeepIdle) ishSleep(); else ishSleepValid = false;
	if (lastSleepType == kSleepTypeDeepIdle) solSleep();
	if (lastSleepType == kSleepTypeDeepIdle) lanSleep(); else lanSleepValid = false;
	lpmSleepValid = false;
	// The LPM registers sit in the same PMC page as the SLP_S0 counter only
	// when that counter is PWRM+0x193C (TGL/ADL-P/RPL-P); checked here.
	if (lpmSupported && counterPage && (counterAddr & 0xFFFu) == 0x93Cu) {
		lpmEn = counterPage[(0x1C78u - 0x1000u) / 4u];
		lpmRes0Sleep = counterPage[(0x1C80u - 0x1000u) / 4u];
		lpmRes3Sleep = counterPage[(0x1C8Cu - 0x1000u) / 4u];
		lpmSleepValid = true;
	}

	if (lastSleepType == kSleepTypeDeepIdle && hpetFixEnabled && hpetReg) hpetClearMatches(nullptr, true);
	entered = false;
	if (dsmEnabled && lastSleepType == kSleepTypeDeepIdle &&
	    (dsmMask[kIntel] || dsmMask[kMicrosoft] || dsmMask[kAMD])) {
		dsmEntry();
		trace(kTraceDsmEntry);
		entered = true;
	}
	// Last step: nothing after us may touch PM1_EN before the halt.
	rtcBlocked = false;
	if (acNoRtc && pm1EnPort && onAC && lastSleepType == kSleepTypeDeepIdle) {
		// Two layers: the RTC's own alarm interrupt enable (CMOS register B
		// AIE), so no alarm event is raised at all, and the ACPI fixed event
		// enable RTC_EN, cleared again at the quiesce action in case the
		// platform re-enabled it.
		cmosBSaved = cmosRead(0x0B);
		if (cmosBSaved & kCmosAie) cmosWrite(0x0B, (uint8_t)(cmosBSaved & ~kCmosAie));
		pm1EnSaved = inw(pm1EnPort);
		if (pm1EnSaved & kPm1RtcEn) outw(pm1EnPort, (uint16_t)(pm1EnSaved & ~kPm1RtcEn));
		rtcBlocked = true;
	}
	ecArm = ecWake && gpe0EnPort && ecGpe != 0xFFFFFFFF && lastSleepType == kSleepTypeDeepIdle;
	ecArmed = false;
	wakeInfoValid = false;
	trace(kTraceSleepEnd);
	DBG("sleep: type %u, dsm %s, counter %llu, rtc wake %s", lastSleepType, entered ? "entry" : "skipped",
	    counterAtSleep, rtcBlocked ? "blocked (AC)" : "allowed");
}

void S0ixStandby::onWake()
{
	trace(kTraceWakeStart);
	// First: give RTC wakes back before anything else runs.
	if (rtcBlocked) {
		(void)cmosRead(0x0C);                    // drop an alarm flag raised while blocked
		if (cmosBSaved & kCmosAie) cmosWrite(0x0B, (uint8_t)(cmosRead(0x0B) | kCmosAie));
		outw(pm1EnPort, (uint16_t)(inw(pm1EnPort) | (pm1EnSaved & kPm1RtcEn)));
		rtcBlocked = false;
		rtcBlockCount++;
	}
	// Leave the EC GPE enable set: it is the EC's runtime GPE, which ACPI keeps
	// enabled while awake anyway. Clearing it here (0.5.4 before this fix) could
	// switch it off for the whole session when ACPI had already re-enabled it,
	// and then no EC event (battery, AC, lid, keys, thermal) was handled.
	ecArmed = false;
	if (wakeInfoValid && ecGpe != 0xFFFFFFFF && (gpe0StsAtWake[ecGpe / 8] >> (ecGpe % 8) & 1))
		ecWakeCount++;
	if (hpetFixEnabled && hpetReg) hpetClearMatches(nullptr, true);
	if (entered) {
		dsmExit();
		entered = false;
	}
	if (lpmSleepValid && counterPage) {
		lpmRes0Wake = counterPage[(0x1C80u - 0x1000u) / 4u];
		lpmRes3Wake = counterPage[(0x1C8Cu - 0x1000u) / 4u];
	}
	hdaWake();
	ishWake();
	solWake();
	lanWake();
	// Before any driver wakes: Apple's accelerator restarts the engines later.
	if (gpuMMIO) {
		dispCapture(dispAtWake, &dispAtSleep);
		if (refclkWA) refclkWake();
		gpuWake();
	}
	wifiPmcsrWake = wifiDev ? wifiDev->configRead16(wifiPmCap + 4) : 0xFFFF;
	sataSample(sataPmcsrWake, sataSstsWake, nullptr);
	counterAtWake = 0;
	readCounter(counterAtWake);
	timeAtWake = mach_absolute_time();
	if (cstateMask) { readCStates(csAtWake); tscAtWake = rdtsc(); }
	sleepCount++;

	// Snapshot this cycle for publish() (plain copies, no registry access).
	snap.sleepCount = sleepCount;
	snap.sleepType = lastSleepType;
	snap.counterAtSleep = counterAtSleep; snap.counterAtWake = counterAtWake;
	snap.timeAtSleep = timeAtSleep; snap.timeAtWake = timeAtWake;
	for (uint32_t i = 0; i < kCStateCount; i++) { snap.csAtSleep[i] = csAtSleep[i]; snap.csAtWake[i] = csAtWake[i]; }
	snap.tscAtSleep = tscAtSleep; snap.tscAtWake = tscAtWake; snap.e2AtSleep = e2AtSleep;
	snap.haltValid = haltValid;
	for (uint32_t i = 0; i < kHaltCount; i++) { snap.haltAtQuiesce[i] = haltAtQuiesce[i]; snap.haltAtActive[i] = haltAtActive[i]; }
	snap.tscAtQuiesce = tscAtQuiesce; snap.tscAtActive = tscAtActive;
	snap.gatingValid = gatingValid;
	for (uint32_t i = 0; i < 8; i++) snap.gatingAtHalt[i] = gatingAtHalt[i];
	snap.pmcHaltValid = pmcHaltValid;
	snap.pmcActiveValid = pmcActiveValid;
	if (pmcActiveValid)
		for (uint32_t i = 0; i < 1024; i++) pmcSnapActive[i] = pmcAtActive[i];
	snap.gpuAtSleep = gpuAtSleep; snap.gpuAtWake = gpuAtWake;
	snap.gpuVerdict = gpuVerdict; snap.gpuResetResult = gpuResetResult;
	snap.gpuResetUs = gpuResetUs; snap.gpuEnginesReady = gpuEnginesReady;
	snap.wifiPmcsrSleep = wifiPmcsrSleep; snap.wifiPmcsrWake = wifiPmcsrWake;
	snap.sataPmcsrSleep = sataPmcsrSleep; snap.sataPmcsrWake = sataPmcsrWake;
	snap.sataSstsSleep = sataSstsSleep; snap.sataSstsWake = sataSstsWake; snap.sataDevslpSleep = sataDevslpSleep;
	snap.hdaValid = hdaSleepValid;
	snap.solValid = solSleepValid; snap.solPmBefore = solPmBefore;
	snap.solPmHalt = solPmHalt; snap.solPmWake = solPmWake; snap.solRestored = solRestored;
	snap.hdaPmSleep = hdaPmSleep; snap.hdaPmWake = hdaPmWake;
	snap.hdaPgSaved = hdaPgSaved; snap.hdaPgAfter = hdaPgAfter;
	snap.hdaCgSaved = hdaCgSaved; snap.hdaCgAfter = hdaCgAfter;
	snap.ishValid = ishSleepValid; snap.ishPmSleep = ishPmSleep;
	snap.ishFwPre = ishFwPre; snap.ishFwPost = ishFwPost; snap.ishAckCount = ishAckCount;
	snap.lpmValid = lpmSleepValid; snap.lpmEn = lpmEn;
	snap.lpmRes0Sleep = lpmRes0Sleep; snap.lpmRes0Wake = lpmRes0Wake;
	snap.lpmRes3Sleep = lpmRes3Sleep; snap.lpmRes3Wake = lpmRes3Wake;
	snap.dispAtSleep = dispAtSleep; snap.dispAtWake = dispAtWake;
	if (pmcHaltValid)
		for (uint32_t i = 0; i < 1024; i++) pmcSnap[i] = pmcAtHalt[i];
	haltValid = gatingValid = pmcHaltValid = pmcActiveValid = false;   // consumed by this cycle
	if (counter && counterFreq) {
		uint64_t mask = counterBits == 64 ? ~0ULL : 0xFFFFFFFFULL;
		totalResidencyUs += ((counterAtWake - counterAtSleep) & mask) * 1000000ULL / counterFreq;
	}
	pendingPublish = true;
	trace(kTraceWakeEnd);

	// Do not touch the registry from the platform-action context.
	if (publishTimer)
		publishTimer->setTimeoutMS(500);
}

void S0ixStandby::publishTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
	S0ixStandby *self = OSDynamicCast(S0ixStandby, owner);
	if (!self) return;
	if (self->pendingPublish) {
		self->publish();
		// The framebuffer restores the display a few seconds after the wake
		// action: take a second look once it should be done.
		if (self->gpuMMIO && sender) {
			self->dispLate = true;
			sender->setTimeoutMS(15000);
		}
	} else if (self->dispLate) {
		self->dispLate = false;
		self->publishDisplay();
		self->publishLog();
		if (OSObject *o = self->getProperty("Display power now"))
			self->setProperty("Display power 15 s after wake", o);
	}
}

void S0ixStandby::publish()
{
	if (!pendingPublish) return;
	pendingPublish = false;
	trace(kTraceDone);
	if (traceByte) {
		char t[48];
		snprintf(t, sizeof(t), "CMOS 0x%02x = 0x%02x", traceByte, cmosRamRead(traceByte));
		setProperty("Sleep trace now", t);
	}
	if (d3Unbound) scanUnbound();

	uint64_t ticks = 0, residencyUs = 0;
	if (counter) {
		uint64_t mask = counterBits == 64 ? ~0ULL : 0xFFFFFFFFULL;
		ticks = (snap.counterAtWake - snap.counterAtSleep) & mask;   // handles one wrap
		if (counterFreq)
			residencyUs = ticks * 1000000ULL / counterFreq;
	}

	// Note: XNU rebases mach_absolute_time over Deep Idle (deep_idle_rebase),
	// so this is NOT the wall-clock sleep length; it is reported for reference.
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(snap.timeAtWake - snap.timeAtSleep, &ns);

	setProperty("Sleep count", (unsigned long long)snap.sleepCount, 32);
	if (acNoRtc && pm1EnPort) {
		setProperty("AC RTC wake blocks", (unsigned long long)rtcBlockCount, 32);
		setProperty("On AC (last check)", onAC);
	}
	publishWakeInfo();
	setProperty("Last sleep type", (unsigned long long)snap.sleepType, 32);
	setProperty("Last DSM entry/exit", snap.sleepType == kSleepTypeDeepIdle && dsmEnabled);
	setProperty("Last residency ticks", (unsigned long long)ticks, 64);
	setProperty("Last residency us", (unsigned long long)residencyUs, 64);
	setProperty("Total residency us", (unsigned long long)totalResidencyUs, 64);
	setProperty("Last action span ns", (unsigned long long)ns, 64);
	setProperty("Residency counter at wake", (unsigned long long)snap.counterAtWake, 64);

	// C-state shares of the sleep: all counters run at TSC rate, and the TSC
	// keeps counting through Deep Idle (unlike rebased mach_absolute_time).
	if (cstateMask && snap.tscAtWake > snap.tscAtSleep) {
		uint64_t tsc = snap.tscAtWake - snap.tscAtSleep;
		setProperty("Last TSC ticks", (unsigned long long)tsc, 64);
		char e2[48];
		snprintf(e2, sizeof(e2), "0x%llx (limit %s)", (unsigned long long)snap.e2AtSleep,
		         pkgLimitName((uint32_t)(snap.e2AtSleep & 0xF)));
		setProperty("Last 0xE2 at sleep", e2);
		if (OSDictionary *d = OSDictionary::withCapacity(kCStateCount)) {
			char line[160]; size_t n = 0; line[0] = 0;
			for (uint32_t i = 0; i < kCStateCount; i++) {
				if (!(cstateMask & (1U << i))) continue;
				uint64_t pct = (snap.csAtWake[i] - snap.csAtSleep[i]) * 100 / tsc;
				if (OSNumber *num = OSNumber::withNumber((unsigned long long)pct, 32)) {
					d->setObject(kCStates[i].name, num);
					num->release();
				}
				if (n + 1 < sizeof(line))
					snAdd(n, sizeof(line), snprintf(line + n, sizeof(line) - n, " %s=%llu%%", kCStates[i].name, (unsigned long long)pct));
			}
			setProperty("Last C-state percent", d);
			d->release();
			LOG("wake #%u: C-states over %llu TSC ticks:%s", snap.sleepCount, (unsigned long long)tsc, line);
		}
	}

	if (snap.haltValid && snap.tscAtActive > snap.tscAtQuiesce) {
		uint64_t tsc = snap.tscAtActive - snap.tscAtQuiesce;
		setProperty("Last halt TSC ticks", (unsigned long long)tsc, 64);
		if (OSDictionary *d = OSDictionary::withCapacity(kHaltCount)) {
			const char *names[kHaltCount];
			names[0] = "CC6 (boot core)"; names[1] = "CC7 (boot core)";
			for (uint32_t i = 0; i < kCStateCount; i++) names[2 + i] = kCStates[i].name;
			for (uint32_t i = 0; i < kHaltCount; i++) {
				if (i >= 2 && !(cstateMask & (1U << (i - 2)))) continue;
				uint64_t pct = (snap.haltAtActive[i] - snap.haltAtQuiesce[i]) * 100 / tsc;
				if (OSNumber *num = OSNumber::withNumber((unsigned long long)pct, 32)) {
					d->setObject(names[i], num);
					num->release();
				}
			}
			setProperty("Last halt C-state percent", d);
			d->release();
		}
	}
	lastResUs = residencyUs;
	publishBlockers();
	publishGPU();
	publishDisplay();
	publishLog();
	if (hpetReg) { uint32_t m = 0; hpetClearMatches(&m, false); publishHpet(m); }
	lanLate();
	if (solDev && snap.solValid) {
		char t[200];
		snprintf(t, sizeof(t), "00:16.3 8086:%04x: D%u (0x%04x) before sleep, D%u (0x%04x) during the halt, D%u (0x%04x) after wake%s",
		         solDid, snap.solPmBefore & 3, snap.solPmBefore, snap.solPmHalt & 3, snap.solPmHalt,
		         snap.solPmWake & 3, snap.solPmWake, snap.solRestored ? "; config header restored after D0" : "");
		setProperty("SOL PCI power state", t);
	}
	if (hdaDev && snap.hdaValid) {
		char h[180];
		snprintf(h, sizeof(h), "00:1f.3 8086:%04x: PMCSR D%u(0x%04x)/D%u(0x%04x), PGCTL 0x%08x->0x%08x, CGCTL 0x%08x->0x%08x",
		         hdaDid, snap.hdaPmSleep & 3, snap.hdaPmSleep, snap.hdaPmWake & 3, snap.hdaPmWake,
		         snap.hdaPgSaved, snap.hdaPgAfter, snap.hdaCgSaved, snap.hdaCgAfter);
		setProperty("HDA PCI power state", h);
	}
	if (ishDev && snap.ishValid) {
		char s[180];
		snprintf(s, sizeof(s), "00:12.0 8086:%04x: ISHTP suspend ack=%u, FWSTS 0x%08x->0x%08x, PMCSR D%u(0x%04x)",
		         ishDid, snap.ishAckCount, snap.ishFwPre, snap.ishFwPost, snap.ishPmSleep & 3, snap.ishPmSleep);
		setProperty("ISH PCI power state", s);
	}
	if (snap.lpmValid) {
		uint32_t d0 = snap.lpmRes0Wake - snap.lpmRes0Sleep;
		uint32_t d3 = snap.lpmRes3Wake - snap.lpmRes3Sleep;
		uint64_t ms0 = (uint64_t)d0 * 1000ULL / 32768ULL;
		uint64_t ms3 = (uint64_t)d3 * 1000ULL / 32768ULL;
		char l[160];
		snprintf(l, sizeof(l), "S0i2.0 %llu.%03llus, S0i3.0 %llu.%03llus (LPM_EN 0x%x)",
		         (unsigned long long)(ms0 / 1000), (unsigned long long)(ms0 % 1000),
		         (unsigned long long)(ms3 / 1000), (unsigned long long)(ms3 % 1000), snap.lpmEn);
		setProperty("Last LPM substates", l);
	}
	if (wifiDev) {
		char w[96];
		snprintf(w, sizeof(w), "at sleep action D%u (0x%04x), at wake action D%u (0x%04x)",
		         snap.wifiPmcsrSleep & 3, snap.wifiPmcsrSleep, snap.wifiPmcsrWake & 3, snap.wifiPmcsrWake);
		setProperty("Wi-Fi PCI power state", w);
	}
	if (sataDev) {
		char sa[224];
		snprintf(sa, sizeof(sa), "at sleep action D%u (0x%04x), link %s (PxSSTS 0x%x, PxDEVSLP 0x%x); "
		         "at wake action D%u (0x%04x), link %s (PxSSTS 0x%x)",
		         snap.sataPmcsrSleep & 3, snap.sataPmcsrSleep, sataIpmName(snap.sataSstsSleep),
		         snap.sataSstsSleep, snap.sataDevslpSleep,
		         snap.sataPmcsrWake & 3, snap.sataPmcsrWake, sataIpmName(snap.sataSstsWake), snap.sataSstsWake);
		setProperty("SATA PCI power state", sa);
	}

	if (snap.pmcHaltValid) {
		if (OSData *d = OSData::withBytes(pmcSnap, sizeof(pmcSnap))) {
			setProperty("PMC page at halt", d);
			d->release();
		}
		snap.pmcHaltValid = false;
	}
	if (snap.pmcActiveValid) {
		if (OSData *d = OSData::withBytes(pmcSnapActive, sizeof(pmcSnapActive))) {
			setProperty("PMC page after halt", d);
			d->release();
		}
		snap.pmcActiveValid = false;
	}

	LOG("wake #%u: sleep type %u, SLP_S0 residency %llu us (%llu ticks)",
	    snap.sleepCount, snap.sleepType, residencyUs, ticks);
}
