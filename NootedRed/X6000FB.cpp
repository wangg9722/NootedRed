// AMDRadeonX6000Framebuffer Patches
//
// Copyright © 2022-2025 ChefKiss. Licensed under the Thou Shalt Not Profit License version 1.5.
// See LICENSE for details.

#include "AmdAtomPspDirectoryDummy.hpp"
#include "AmdAtomVramInfoIGP.hpp"
#include <ASICCaps.hpp>
#include <GPUDriversAMD/ATOMBIOS.hpp>
#include <GPUDriversAMD/CAIL/ASICCaps.hpp>
#include <GPUDriversAMD/FB/AmdAsicInfo.hpp>
#include <GPUDriversAMD/FB/AmdDeviceMemoryManager.hpp>
#include <GPUDriversAMD/FB/VidMemType.hpp>
#include <GPUDriversAMD/Family.hpp>
#include <GPUDriversAMD/RavenIPOffset.hpp>
#include <Headers/kern_mach.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOReturn.h>
#include <IOKit/IOTypes.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSString.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/acpi/IOACPIPlatformExpert.h>
#include <Kexts.hpp>
#include <NRed.hpp>
#include <NRedAudio.hpp>
#include <PenguinWizardry/KernelVersion.hpp>
#include <PenguinWizardry/PatcherPlus.hpp>
#include <Regs/OSSSYS_4.hpp>
#include <Regs/SMUIO.hpp>
#include <X6000FB.hpp>
#include <libkern/OSTypes.h>
#include <mach/i386/vm_param.h>
#include <mach/i386/vm_types.h>
#include <mach/kern_return.h>

static const UInt8 kCailAsicCapsTablePattern[] = {0x6E, 0x00, 0x00, 0x00, 0x98, 0x67, 0x00, 0x00,
                                                  0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
                                                  0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};

static const UInt8 kPopulateVramInfoPattern[]     = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48,
                                                     0x81, 0xEC, 0x08, 0x01, 0x00, 0x00, 0x40, 0x89, 0xF0, 0x40,
                                                     0x89, 0xF0, 0x4C, 0x8D, 0xBD, 0xE0, 0xFE, 0xFF, 0xFF};
static const UInt8 kPopulateVramInfoPatternMask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                     0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF0, 0xFF, 0xF0, 0xF0,
                                                     0xFF, 0xF0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

static const UInt8 kIH40IVRingInitHardwarePattern[]     = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41,
                                                           0x55, 0x41, 0x54, 0x53, 0x50, 0x40, 0x89, 0xF0, 0x49,
                                                           0x89, 0xF0, 0x40, 0x8B, 0x00, 0x00, 0x44, 0x00, 0x00};
static const UInt8 kIH40IVRingInitHardwarePatternMask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                           0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF0, 0xFF, 0xF0, 0xFF,
                                                           0xFF, 0xF0, 0xF0, 0xFF, 0x00, 0x00, 0xFF, 0xFF, 0xFF};

static const UInt8      kIRQMGRWriteRegisterCallPattern[]          = {0xBE, 0x4F, 0x0E, 0x00, 0x00, 0x4C, 0x89, 0xF7,
                                                                      0x89, 0xC2, 0xE8, 0x00, 0x00, 0x00, 0x00};
static const UInt8      kIRQMGRWriteRegisterCallPatternMask[]      = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                                      0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};
static constexpr size_t kIRQMGRWriteRegisterCallPatternJumpInstOff = 10;

static const UInt8      kIRQMGRReadRegisterCallPattern[]          = {0xBE, 0x4F, 0x0E, 0x00, 0x00, 0x4C, 0x89,
                                                                     0xF7, 0xE8, 0x00, 0x00, 0x00, 0x00};
static const UInt8      kIRQMGRReadRegisterCallPatternMask[]      = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                                     0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};
static constexpr size_t kIRQMGRReadRegisterCallPatternJumpInstOff = 8;

static const UInt8 kDpReceiverPowerCtrlPattern[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53,
                                                    0x48, 0x83, 0xEC, 0x10, 0x89, 0xF3, 0xB0, 0x02, 0x28, 0xD8};
static const UInt8 kDpReceiverPowerCtrlPattern1404[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56,
                                                        0x41, 0x54, 0x53, 0x48, 0x83, 0xEC, 0x10, 0x41,
                                                        0x89, 0xF7, 0xB0, 0x02, 0x44, 0x28, 0xF8};

static const UInt8      kCreateVramInfoCallPattern[]          = {0x48, 0x8B, 0x7B, 0x18, 0x48, 0x8B, 0x43, 0x20, 0x0F,
                                                                 0xB7, 0x70, 0x3C, 0xE8, 0x00, 0x00, 0x00, 0x00};
static const UInt8      kCreateVramInfoCallPatternMask[]      = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                                 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};
static constexpr UInt32 kCreateVramInfoCallPatternJumpInstOff = 12;

static const UInt8      kCreatePspDirectoryCallPattern[]     = {0x48, 0x8B, 0x7B, 0x18, 0x48, 0x8B, 0x43, 0x20, 0x0F,
                                                                0xB7, 0x70, 0x16, 0xE8, 0x00, 0x00, 0x00, 0x00};
static const UInt8      kCreatePspDirectoryCallPatternMask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                                0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};
static constexpr UInt32 kCreatePspDirectoryCallPatternJumpInstOff = 12;

static const UInt8      kCreateObjectInfoCallPattern[]          = {0x48, 0x8B, 0x7B, 0x18, 0x48, 0x8B, 0x43, 0x20, 0x0F,
                                                                   0xB7, 0x70, 0x30, 0xE8, 0x00, 0x00, 0x00, 0x00};
static const UInt8      kCreateObjectInfoCallPatternMask[]      = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                                   0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00};
static constexpr UInt32 kCreateObjectInfoCallPatternJumpInstOff = 12;

// Fix register read (0xD31 -> 0xD2F) and family ID (0x8F -> 0x8E).
static const UInt8 kPopulateDeviceInfoOriginal[]{0xBE, 0x31, 0x0D, 0x00, 0x00, 0xFF, 0x90, 0x40, 0x01,
                                                 0x00, 0x00, 0xC7, 0x43, 0x00, 0x8F, 0x00, 0x00, 0x00};
static const UInt8 kPopulateDeviceInfoMask[]{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                             0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};
static const UInt8 kPopulateDeviceInfoPatched[]{0xBE, 0x2F, 0x0D, 0x00, 0x00, 0xFF, 0x90, 0x40, 0x01,
                                                0x00, 0x00, 0xC7, 0x43, 0x00, 0x8E, 0x00, 0x00, 0x00};

// Remove check for Navi family
static const UInt8 kInitializeDmcubServices1Original[] = {0x81, 0x79, 0x2C, 0x8F, 0x00, 0x00, 0x00};
static const UInt8 kInitializeDmcubServices1Patched[]  = {0x39, 0xC0, 0x66, 0x90, 0x66, 0x90, 0x90};

// Set DMCUB ASIC constant to DCN 2.1
static const UInt8 kInitializeDmcubServices2Original[] = {0x83, 0xC0, 0xC4, 0x83, 0xF8, 0x0A, 0xB8,
                                                          0x03, 0x00, 0x00, 0x00, 0x83, 0xD0, 0x00};
static const UInt8 kInitializeDmcubServices2Patched[]  = {0xB8, 0x02, 0x00, 0x00, 0x00, 0x66, 0x90,
                                                          0x66, 0x90, 0x66, 0x90, 0x66, 0x90, 0x90};

// Ditto, 14.4+
static const UInt8 kInitializeDmcubServices2Original1404[] = {0x83, 0xC0, 0xC4, 0x31, 0xC9, 0x83,
                                                              0xF8, 0x0A, 0x83, 0xD1, 0x03};
static const UInt8 kInitializeDmcubServices2Patched1404[]  = {0xB9, 0x02, 0x00, 0x00, 0x00, 0x66,
                                                              0x90, 0x66, 0x90, 0x66, 0x90};

// Ditto, 10.15
static const UInt8 kInitializeDmcubServices2Original1015[] = {0xC7, 0x46, 0x20, 0x01, 0x00, 0x00, 0x00};
static const UInt8 kInitializeDmcubServices2Patched1015[]  = {0xC7, 0x46, 0x20, 0x02, 0x00, 0x00, 0x00};

// 10.15: Set inst_const_size/bss_data_size to 0. To disable DMCUB firmware loading logic.
static const UInt8 kInitializeHardware1Original[] = {0x49, 0xBC, 0x00, 0x0A, 0x01, 0x00, 0xF4, 0x01, 0x00, 0x00};
static const UInt8 kInitializeHardware1Patched[]  = {0x49, 0xC7, 0xC4, 0x00, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90};

// 10.15: Set fw_inst_const to nullptr, pt.2 of above.
static const UInt8 kInitializeHardware2Original[]     = {0x4C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4C, 0x00, 0x00,
                                                         0x10, 0x4C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4C};
static const UInt8 kInitializeHardware2OriginalMask[] = {0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00,
                                                         0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF};
static const UInt8 kInitializeHardware2Patched[]      = {0x49, 0xC7, 0xC5, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
static const UInt8 kInitializeHardware2PatchedMask[]  = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00,
                                                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// 10.15: Disable DMCUB firmware loading from DAL. HWLibs should be doing that.
static const UInt8 kAmdDalServicesInitializeOriginal[]     = {0xBE, 0x01, 0x00, 0x00, 0x00, 0xE8, 0x00,
                                                              0x00, 0x00, 0x00, 0x49, 0x00, 0x00, 0x60};
static const UInt8 kAmdDalServicesInitializeOriginalMask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00,
                                                              0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0xFF};
static const UInt8 kAmdDalServicesInitializePatched[]      = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                                              0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
static const UInt8 kAmdDalServicesInitializePatchedMask[]  = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00,
                                                              0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

// Change cursor and underflow tracker count to 4 instead of 6.
static const UInt8 kCreateControllerServicesOriginal[]     = {0x40, 0x00, 0x00, 0x40, 0x83, 0x00, 0x06};
static const UInt8 kCreateControllerServicesOriginalMask[] = {0xF0, 0x00, 0x00, 0xF0, 0xFF, 0x00, 0xFF};
static const UInt8 kCreateControllerServicesPatched[]      = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04};
static const UInt8 kCreateControllerServicesPatchedMask[]  = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F};

// Ditto, 10.15.
static const UInt8 kCreateControllerServicesOriginal1015[]     = {0x48, 0x00, 0x00, 0x48, 0x83, 0x00, 0x05};
static const UInt8 kCreateControllerServicesOriginalMask1015[] = {0xFF, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0xFF};
static const UInt8 kCreateControllerServicesPatched1015[]      = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03};
static const UInt8 kCreateControllerServicesPatchedMask1015[]  = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0F};

// Change cursor count to 4 instead of 6.
static const UInt8 kSetupCursorsOriginal[]     = {0x40, 0x83, 0x00, 0x05};
static const UInt8 kSetupCursorsOriginalMask[] = {0xF0, 0xFF, 0x00, 0xFF};
static const UInt8 kSetupCursorsPatched[]      = {0x00, 0x00, 0x00, 0x03};
static const UInt8 kSetupCursorsPatchedMask[]  = {0x00, 0x00, 0x00, 0x0F};

// Ditto, 12.0+.
static const UInt8 kSetupCursorsOriginal12[]     = {0x40, 0x83, 0x00, 0x06};
static const UInt8 kSetupCursorsOriginalMask12[] = {0xF0, 0xFF, 0x00, 0xFF};
static const UInt8 kSetupCursorsPatched12[]      = {0x00, 0x00, 0x00, 0x04};
static const UInt8 kSetupCursorsPatchedMask12[]  = {0x00, 0x00, 0x00, 0x0F};

// Change link count to 4 instead of 6.
static const UInt8 kCreateLinksOriginal[]     = {0x06, 0x00, 0x00, 0x00, 0x40};
static const UInt8 kCreateLinksOriginalMask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xF0};
static const UInt8 kCreateLinksPatched[]      = {0x04, 0x00, 0x00, 0x00, 0x00};
static const UInt8 kCreateLinksPatchedMask[]  = {0x0F, 0x00, 0x00, 0x00, 0x00};

// Remove new FB count condition so we can restore the original behaviour before Ventura.
static const UInt8 kControllerPowerUpOriginal[]     = {0x38, 0xC8, 0x0F, 0x42, 0xC8, 0x88, 0x8F,
                                                       0xBC, 0x00, 0x00, 0x00, 0x72, 0x00};
static const UInt8 kControllerPowerUpOriginalMask[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                                       0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
static const UInt8 kControllerPowerUpReplace[]      = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                                       0x00, 0x00, 0x00, 0x00, 0xEB, 0x00};
static const UInt8 kControllerPowerUpReplaceMask[]  = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                                       0x00, 0x00, 0x00, 0x00, 0xFF, 0x00};

// Remove new problematic Ventura pixel clock multiplier calculation which causes timing validation mishaps.
static const UInt8 kValidateDetailedTimingOriginal[] = {0x66, 0x0F, 0x2E, 0xC1, 0x76, 0x06, 0xF2, 0x0F, 0x5E, 0xC1};
static const UInt8 kValidateDetailedTimingPatched[]  = {0x66, 0x0F, 0x2E, 0xC1, 0x66, 0x90, 0xF2, 0x0F, 0x5E, 0xC1};

static X6000FB moduleInstance;

X6000FB& X6000FB::singleton() { return moduleInstance; }

// 诊断用：记录 WindowServer/CoreDisplay 对 framebuffer 的属性请求（IOSelect 4CC），
// 用于判断"局部提交/局部刷新"能力是在哪一层被拒绝的。
// 默认不安装，调试时用 -NRedFbAttrProbe 打开；收集满 48 个不同属性后不再有任何开销。
static mach_vm_address_t gOrgAmdFbSetAttribute{0};

static IOReturn wrapAmdFbSetAttribute(IOService* const self, const UInt32 attribute, const uintptr_t value)
{
    const IOReturn ret = FunctionCast(wrapAmdFbSetAttribute, gOrgAmdFbSetAttribute)(self, attribute, value);

    static UInt32 seen[48];
    static UInt32 nSeen{0};
    static UInt32 pairs[96];
    static UInt32 nPairs{0};

    // setAttribute 会被多个进程并发调用：用原子占位，避免 attribute/ret 配对错位或越界。
    const UInt32 seenCount = __atomic_load_n(&nSeen, __ATOMIC_ACQUIRE);
    if (seenCount >= arrsize(seen)) { return ret; }

    bool known = false;
    for (UInt32 i = 0; i < seenCount && i < arrsize(seen); i++) {
        if (__atomic_load_n(&seen[i], __ATOMIC_ACQUIRE) == attribute) {
            known = true;
            break;
        }
    }
    if (known) { return ret; }

    const UInt32 seenSlot = __atomic_fetch_add(&nSeen, 1U, __ATOMIC_ACQ_REL);
    if (seenSlot >= arrsize(seen)) { return ret; }
    __atomic_store_n(&seen[seenSlot], attribute, __ATOMIC_RELEASE);

    const UInt32 pairSlot = __atomic_fetch_add(&nPairs, 2U, __ATOMIC_ACQ_REL);
    if (pairSlot + 1 >= arrsize(pairs)) { return ret; }
    __atomic_store_n(&pairs[pairSlot], attribute, __ATOMIC_RELEASE);
    __atomic_store_n(&pairs[pairSlot + 1], static_cast<UInt32>(ret), __ATOMIC_RELEASE);

    char fourcc[5] = { static_cast<char>(attribute >> 24), static_cast<char>(attribute >> 16),
                       static_cast<char>(attribute >> 8), static_cast<char>(attribute), 0 };
    for (int i = 0; i < 4; i++) {
        if (fourcc[i] < 32 || fourcc[i] > 126) { fourcc[i] = '.'; }
    }
    // 发布长度取原子读，避免把其它线程写了一半的槽位一起交出去。
    const UInt32 published = __atomic_load_n(&nPairs, __ATOMIC_ACQUIRE);
    const UInt32 publishLen = published < arrsize(pairs) ? published : static_cast<UInt32>(arrsize(pairs));
    if (auto* d = OSData::withBytes(pairs, sizeof(UInt32) * publishLen)) {
        self->setProperty("NRedFbAttrLog", d);
        d->release();
    }
    IOLog("NRed fbAttr 0x%08X '%s' value=0x%llX ret=0x%X\n", attribute, fourcc,
          static_cast<unsigned long long>(value), ret);
    return ret;
}

void X6000FB::processKext(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size)
{
    if (kextIOGraphicsFamily.loadIndex == id) {
        KernelPatcher::RouteRequest request{"__ZN21AppleBacklightDisplay5startEP9IOService", wrapDisplayStart,
                                            this->orgDisplayStart};
        if (!patcher.routeMultiple(id, &request, 1, slide, size)) {
            patcher.clearError();
            NRed::singleton().setProp32("NRedDisplayStartHook", 0);
            SYSLOG("X6000FB", "failed to route AppleBacklightDisplay::start");
        }
        else {
            NRed::singleton().setProp32("NRedDisplayStartHook", 1);
        }
        return;
    }

    if (kextRadeonX6000Framebuffer.loadIndex != id) { return; }

    NRed::singleton().hwLateInit();

    CAILAsicCapsEntry*                   orgAsicCapsTable       = nullptr;
    void*                                orgAmdAsicInfoNavi10VT = nullptr;
    PenguinWizardry::PatternSolveRequest solveRequests[]        = {
        {"__ZL20CAIL_ASIC_CAPS_TABLE", orgAsicCapsTable, kCailAsicCapsTablePattern},
        {"__ZN37AMDRadeonX6000_AmdDeviceMemoryManager17mapMemorySubRangeE25AmdReservedMemorySelectoryyj",
         this->mapMemorySubRange},
        {"__ZTV32AMDRadeonX6000_AmdAsicInfoNavi10", orgAmdAsicInfoNavi10VT},
        {"__ZNK34AMDRadeonX6000_AmdBiosParserHelper20readEfiAtomBiosImageEPhm", this->readEfiAtomBiosImage},
        {"__ZNK34AMDRadeonX6000_AmdBiosParserHelper20readPciAtomBiosImageEPhm", this->readPciAtomBiosImage},
        {"__ZNK34AMDRadeonX6000_AmdBiosParserHelper21validateAtomBiosImageEPhm", this->validateAtomBiosImage},
    };
    PANIC_COND(!PenguinWizardry::PatternSolveRequest::solveAll(patcher, id, solveRequests, slide, size), "X6000FB",
               "Failed to resolve symbols");

    PANIC_COND(MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS, "X6000FB",
               "Failed to enable kernel writing");
    getMember<decltype(getGpuBrandingNameListRenoir)*>(orgAmdAsicInfoNavi10VT, 0x228) =
        NRed::singleton().getAttributes().isRenoir()  ? getGpuBrandingNameListRenoir :
        NRed::singleton().getAttributes().isPicasso() ? getGpuBrandingNameListPicasso :
                                                        getGpuBrandingNameListRaven;
    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);

    if (checkKernelArgument("-NRedDPDelay")) {
        if (currentKernelVersion() >= MACOS_14_4) {
            PenguinWizardry::PatternRouteRequest request{"_dp_receiver_power_ctrl", wrapDpReceiverPowerCtrl,
                                                         this->orgDpReceiverPowerCtrl, kDpReceiverPowerCtrlPattern1404};
            PANIC_COND(!request.route(patcher, id, slide, size), "X6000FB",
                       "Failed to route dp_receiver_power_ctrl (14.4+)");
        }
        else {
            PenguinWizardry::PatternRouteRequest request{"_dp_receiver_power_ctrl", wrapDpReceiverPowerCtrl,
                                                         this->orgDpReceiverPowerCtrl, kDpReceiverPowerCtrlPattern};
            PANIC_COND(!request.route(patcher, id, slide, size), "X6000FB", "Failed to route dp_receiver_power_ctrl");
        }
    }

    if (currentKernelVersion() >= MACOS_13) {
        this->orgMessageAccelerator = patcher.solveSymbol<decltype(this->orgMessageAccelerator)>(
            id, "__ZNK34AMDRadeonX6000_AmdRadeonController18messageAcceleratorE25_eAMDAccelIOFBRequestTypePvS1_S1_",
            slide, size);
        PANIC_COND(this->orgMessageAccelerator == nullptr, "X6000FB", "Failed to resolve messageAccelerator");

        KernelPatcher::RouteRequest request{"__ZN34AMDRadeonX6000_AmdRadeonController7powerUpEv", wrapControllerPowerUp,
                                            this->orgControllerPowerUp};
        PANIC_COND(!patcher.routeMultiple(id, &request, 1, slide, size), "X6000FB", "Failed to route powerUp");

        const PenguinWizardry::MaskedLookupPatch patches[] = {
            {&kextRadeonX6000Framebuffer, kControllerPowerUpOriginal, kControllerPowerUpOriginalMask,
             kControllerPowerUpReplace, kControllerPowerUpReplaceMask, 1},
            {&kextRadeonX6000Framebuffer, kValidateDetailedTimingOriginal, kValidateDetailedTimingPatched, 1},
        };
        PANIC_COND(!PenguinWizardry::MaskedLookupPatch::applyAll(patcher, patches, slide, size), "X6000FB",
                   "Failed to apply logic revert patches");
    }

    PenguinWizardry::PatternRouteRequest requests[] = {
        {"__ZNK15AmdAtomVramInfo16populateVramInfoER16AtomFirmwareInfo", wrapPopulateVramInfo, kPopulateVramInfoPattern,
         kPopulateVramInfoPatternMask},
        {"__ZNK32AMDRadeonX6000_AmdAsicInfoNavi1027getEnumeratedRevisionNumberEv", getEnumeratedRevision},
        {"__ZN41AMDRadeonX6000_AmdDeviceMemoryManagerNavi21intializeReservedVramEv", initialiseReservedVRAM},
        {"__ZN38AMDRadeonX6000_AmdRadeonControllerNavi19setupBootWatermarksEv", dummyIOReturnSuccess},
        {"__ZNK30AMDRadeonX6000_AmdAgdcServices13getVendorInfoEP16AGDCVendorInfo_tm", wrapGetVendorInfo,
         this->orgGetVendorInfo},
        {"__ZN34AMDRadeonX6000_AmdBiosParserHelper12readAtomBiosEv", readAtomBios},
    };
    PANIC_COND(!PenguinWizardry::PatternRouteRequest::routeAll(patcher, id, requests, slide, size), "X6000FB",
               "Failed to route symbols");

    // 音频链路的唯一触发点是链路能力上报，与参考实现一致；路由失败则跳过（不影响无声以外的行为）。
    KernelPatcher::RouteRequest linkInfoRequest{
        "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer27reportCapabilities_LinkInfoEv", wrapReportCapabilitiesLinkInfo,
        this->orgReportCapabilitiesLinkInfo};
    if (!patcher.routeMultiple(id, &linkInfoRequest, 1, slide, size)) {
        patcher.clearError();
        SYSLOG("X6000FB", "Optional route reportCapabilities_LinkInfo unavailable; continuing");
    }

    PenguinWizardry::JumpPatternRouteRequest atombiosRequests[] = {
        {"__ZN15AmdAtomVramInfo14createVramInfoEP15AmdAtomFwHelperj", wrapCreateVramInfo, this->orgCreateVramInfo,
         kCreateVramInfoCallPattern, kCreateVramInfoCallPatternMask, kCreateVramInfoCallPatternJumpInstOff},
        {"__ZN17AmdAtomObjectInfo16createObjectInfoEP15AmdAtomFwHelperj", wrapCreateObjectInfo,
         this->orgCreateObjectInfo, kCreateObjectInfoCallPattern, kCreateObjectInfoCallPatternMask,
         kCreateObjectInfoCallPatternJumpInstOff},
    };
    PANIC_COND(!PenguinWizardry::JumpPatternRouteRequest::routeAll(patcher, id, atombiosRequests, slide, size),
               "X6000FB", "Failed to route ATOMBIOS-related functions");

    if (currentKernelVersion() >= MACOS_11) {
        PenguinWizardry::JumpPatternRouteRequest createPspDirectoryRequest{
            "__ZN19AmdAtomPspDirectory18createPspDirectoryEP15AmdAtomFwHelperj",
            wrapCreatePspDirectory,
            this->orgCreatePspDirectory,
            kCreatePspDirectoryCallPattern,
            kCreatePspDirectoryCallPatternMask,
            kCreatePspDirectoryCallPatternJumpInstOff};
        PANIC_COND(!createPspDirectoryRequest.route(patcher, id, slide, size), "X6000FB",
                   "Failed to route createPspDirectory");

        if (currentKernelVersion() <= MACOS_12_X) {
            PenguinWizardry::PatternRouteRequest getTriageHardwareDataRequest{
                "__ZN38AMDRadeonX6000_AmdRadeonControllerNavi21getTriageHardwareDataEjP12_AMD_TRIAGE_",
                NRed::singleton().getAttributes().isRenoir() ? getTriageHardwareDataRN : getTriageHardwareDataRV};
            PANIC_COND(!getTriageHardwareDataRequest.route(patcher, id, slide, size), "X6000FB",
                       "Failed to route getTriageHardwareData");
        }

        KernelPatcher::RouteRequest request{
            "__ZN32AMDRadeonX6000_AmdRegisterAccess20createRegisterAccessERNS_8InitDataE", wrapCreateRegisterAccess,
            this->orgCreateRegisterAccess};
        PANIC_COND(!patcher.routeMultiple(id, &request, 1, slide, size), "X6000FB",
                   "Failed to route createRegisterAccess");
        KernelPatcher::RouteRequest edidRequest{
            "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer5startEP9IOService", wrapFramebufferStart,
            this->orgFramebufferStart};
        PANIC_COND(!patcher.routeMultiple(id, &edidRequest, 1, slide, size), "X6000FB",
                   "Failed to route AMD framebuffer start");
    }

    if (NRed::singleton().getAttributes().isRenoir()) {
        PenguinWizardry::PatternRouteRequest request{"_IH_4_0_IVRing_InitHardware", wrapIH40IVRingInitHardware,
                                                     this->orgIH40IVRingInitHardware, kIH40IVRingInitHardwarePattern,
                                                     kIH40IVRingInitHardwarePatternMask};
        PANIC_COND(!request.route(patcher, id, slide, size), "X6000FB", "Failed to route IH_4_0_IVRing_InitHardware");
        PenguinWizardry::JumpPatternRouteRequest jumpPatternRequest{"_IRQMGR_WriteRegister",
                                                                    wrapIRQMGRWriteRegister,
                                                                    this->orgIRQMGRWriteRegister,
                                                                    kIRQMGRWriteRegisterCallPattern,
                                                                    kIRQMGRWriteRegisterCallPatternMask,
                                                                    kIRQMGRWriteRegisterCallPatternJumpInstOff};
        PANIC_COND(!jumpPatternRequest.route(patcher, id, slide, size), "X6000FB",
                   "Failed to route IRQMGR_WriteRegister");
        PenguinWizardry::JumpPatternSolveRequest jumpPatternSolveRequest{
            "_IRQMGR_ReadRegister", this->irqMGRReadRegister, kIRQMGRReadRegisterCallPattern,
            kIRQMGRReadRegisterCallPatternMask, kIRQMGRReadRegisterCallPatternJumpInstOff};
        PANIC_COND(!jumpPatternSolveRequest.solve(patcher, id, slide, size), "X6000FB",
                   "Failed to solve IRQMGR_ReadRegister");
    }

    const PenguinWizardry::MaskedLookupPatch patch{&kextRadeonX6000Framebuffer, kPopulateDeviceInfoOriginal,
                                                   kPopulateDeviceInfoMask,     kPopulateDeviceInfoPatched,
                                                   kPopulateDeviceInfoMask,     1};
    PANIC_COND(!patch.apply(patcher, slide, size), "X6000FB", "Failed to apply populateDeviceInfo patch");

    if (NRed::singleton().getAttributes().isRenoir()) {
        {
            KernelPatcher::RouteRequest attrReq{
                "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer12setAttributeEjm", wrapAmdFbSetAttribute,
                gOrgAmdFbSetAttribute};
            if (!checkKernelArgument("-NRedFbAttrProbe")) {
                NRed::singleton().setProp32("NRedAttrProbe", 0);   // 0 = 默认关闭
            }
            else if (patcher.routeMultiple(id, &attrReq, 1, slide, size)) {
                NRed::singleton().setProp32("NRedAttrProbe", 1);
                IOLog("NRed setAttribute probe routed\n");
            }
            else {
                NRed::singleton().setProp32("NRedAttrProbe", 2);
                IOLog("NRed setAttribute probe route failed\n");
                patcher.clearError();
            }
        }
        const PenguinWizardry::MaskedLookupPatch patch{&kextRadeonX6000Framebuffer, kInitializeDmcubServices1Original,
                                                       kInitializeDmcubServices1Patched, 1};
        PANIC_COND(!patch.apply(patcher, slide, size), "X6000FB",
                   "Failed to apply initializeDmcubServices family id patch");
        if (currentKernelVersion() <= MACOS_10_15_X) {
            const PenguinWizardry::MaskedLookupPatch patches[] = {
                {&kextRadeonX6000Framebuffer, kInitializeDmcubServices2Original1015,
                 kInitializeDmcubServices2Patched1015, 1},
                {&kextRadeonX6000Framebuffer, kInitializeHardware1Original, kInitializeHardware1Patched, 1},
                {&kextRadeonX6000Framebuffer, kInitializeHardware2Original, kInitializeHardware2OriginalMask,
                 kInitializeHardware2Patched, kInitializeHardware2PatchedMask, 1},
                {&kextRadeonX6000Framebuffer, kAmdDalServicesInitializeOriginal, kAmdDalServicesInitializeOriginalMask,
                 kAmdDalServicesInitializePatched, kAmdDalServicesInitializePatchedMask, 1},
            };
            PANIC_COND(!PenguinWizardry::MaskedLookupPatch::applyAll(patcher, patches, slide, size), "X6000FB",
                       "Failed to apply AmdDalDmcubService and AmdDalServices::initialize patches (10.15)");
        }
        else if (currentKernelVersion() >= MACOS_14_4) {
            const PenguinWizardry::MaskedLookupPatch patch{&kextRadeonX6000Framebuffer,
                                                           kInitializeDmcubServices2Original1404,
                                                           kInitializeDmcubServices2Patched1404, 1};
            PANIC_COND(!patch.apply(patcher, slide, size), "X6000FB",
                       "Failed to apply initializeDmcubServices ASIC patch (14.4+)");
        }
        else {
            const PenguinWizardry::MaskedLookupPatch patch{
                &kextRadeonX6000Framebuffer, kInitializeDmcubServices2Original, kInitializeDmcubServices2Patched, 1};
            PANIC_COND(!patch.apply(patcher, slide, size), "X6000FB",
                       "Failed to apply initializeDmcubServices ASIC patch");
        }
    }

    PANIC_COND(MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS, "X6000FB",
               "Failed to enable kernel writing");
    orgAsicCapsTable->familyId = AMD_FAMILY_RAVEN;
    orgAsicCapsTable->ddiCaps  = NRed::singleton().getAttributes().isRenoirE() ? ddiCapsRenoirE :
                                 NRed::singleton().getAttributes().isRenoir()  ? ddiCapsRenoir :
                                                                                 ddiCapsRaven;
    orgAsicCapsTable->deviceId = NRed::singleton().getDeviceID();
    orgAsicCapsTable->revision = NRed::singleton().getDevRevision();
    orgAsicCapsTable->extRevision =
        static_cast<UInt32>(NRed::singleton().getEnumRevision()) + NRed::singleton().getDevRevision();
    orgAsicCapsTable->pciRevision = NRed::singleton().getPciRevision();
    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
    DBGLOG("X6000FB", "Applied DDI Caps patches");

    // We need to patch the kext to create only 4 cursors, links and underflow trackers.
    auto* const orgCreateControllerServices = patcher.solveSymbol<void*>(
        id, "__ZN40AMDRadeonX6000_AmdRadeonControllerNavi1024createControllerServicesEv", slide, size, true);
    PANIC_COND(orgCreateControllerServices == nullptr, "X6000FB", "Failed to solve createControllerServices");

    auto* const orgSetupCursors =
        patcher.solveSymbol<void*>(id, "__ZN34AMDRadeonX6000_AmdRadeonController12setupCursorsEv", slide, size, true);
    PANIC_COND(orgSetupCursors == nullptr, "X6000FB", "Failed to solve setupCursors");

    auto* const orgCreateLinks =
        patcher.solveSymbol<void*>(id, "__ZN34AMDRadeonX6000_AmdRadeonController11createLinksEv", slide, size, true);
    PANIC_COND(orgCreateLinks == nullptr, "X6000FB", "Failed to solve createLinks");

    if (currentKernelVersion() <= MACOS_10_15_X) {
        PANIC_COND(!KernelPatcher::findAndReplaceWithMask(
                       orgCreateControllerServices, PAGE_SIZE, kCreateControllerServicesOriginal1015,
                       kCreateControllerServicesOriginalMask1015, kCreateControllerServicesPatched1015,
                       kCreateControllerServicesPatchedMask1015, 1, 0),
                   "X6000FB", "Failed to apply createControllerServices patch (10.15)");
    }
    else {
        PANIC_COND(!KernelPatcher::findAndReplaceWithMask(
                       orgCreateControllerServices, PAGE_SIZE, kCreateControllerServicesOriginal,
                       kCreateControllerServicesOriginalMask, kCreateControllerServicesPatched,
                       kCreateControllerServicesPatchedMask, 2, 0),
                   "X6000FB", "Failed to apply createControllerServices patch");
    }

    if (currentKernelVersion() >= MACOS_12) {
        PANIC_COND(!KernelPatcher::findAndReplaceWithMask(orgSetupCursors, PAGE_SIZE, kSetupCursorsOriginal12,
                                                          kSetupCursorsOriginalMask12, kSetupCursorsPatched12,
                                                          kSetupCursorsPatchedMask12, 1, 0),
                   "X6000FB", "Failed to apply setupCursors patch (12.0+)");
    }
    else {
        PANIC_COND(!KernelPatcher::findAndReplaceWithMask(orgSetupCursors, PAGE_SIZE, kSetupCursorsOriginal,
                                                          kSetupCursorsOriginalMask, kSetupCursorsPatched,
                                                          kSetupCursorsPatchedMask, 1, 0),
                   "X6000FB", "Failed to apply setupCursors patch");
    }

    PANIC_COND(!KernelPatcher::findAndReplaceWithMask(orgCreateLinks, PAGE_SIZE, kCreateLinksOriginal,
                                                      kCreateLinksOriginalMask, kCreateLinksPatched,
                                                      kCreateLinksPatchedMask, 1, 0),
               "X6000FB", "Failed to apply createLinks patch");
}

UInt16 X6000FB::getEnumeratedRevision() { return NRed::singleton().getEnumRevision(); }

enum IRQMgrIVRingMemoryType
{
    IRQMgrIVRingMemoryTypeGART        = 0x0,
    IRQMgrIVRingMemoryTypeSysPhysical = 0x1,
    IRQMgrIVRingMemoryTypeFB          = 0x2,
};

bool X6000FB::wrapIH40IVRingInitHardware(void* const ctx, void* const ring)
{
    if (getMember<IRQMgrIVRingMemoryType>(ring, 0x24) == IRQMgrIVRingMemoryTypeSysPhysical) {
        singleton().orgIRQMGRWriteRegister(ctx, IH_CHICKEN,
                                           singleton().irqMGRReadRegister(ctx, IH_CHICKEN) | IH_MC_SPACE_GPA_ENABLE);
    }
    return FunctionCast(wrapIH40IVRingInitHardware, singleton().orgIH40IVRingInitHardware)(ctx, ring);
}

void X6000FB::wrapIRQMGRWriteRegister(void* const ctx, const UInt64 off, UInt32 value)
{
    if (off == IH_CLK_CTRL) {
        if ((value & getBit(IH_DBUS_MUX_CLK_SOFT_OVERRIDE_SHIFT)) != 0) {
            value |= getBit(IH_IH_BUFFER_MEM_CLK_SOFT_OVERRIDE_SHIFT);
        }
    }
    singleton().orgIRQMGRWriteRegister(ctx, off, value);
}

void* X6000FB::wrapCreateRegisterAccess(void* const initData)
{
    getMember<UInt32>(initData, 0x24) = SMUIO_BASE_0 + ROM_INDEX;
    getMember<UInt32>(initData, 0x28) = SMUIO_BASE_0 + ROM_DATA;
    return FunctionCast(wrapCreateRegisterAccess, singleton().orgCreateRegisterAccess)(initData);
}

IOReturn X6000FB::initialiseReservedVRAM(void* const self)
{
#define CHECK(_expr)                                                     \
    if (const auto ret = _expr; ret != kIOReturnSuccess) { return ret; }
    static constexpr IOOptionBits mapOptions = kIOMapWriteCombineCache | kIOMapAnywhere;
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor1_32bpp, 0, 0x40000, mapOptions));
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor1_2bpp, 0x40000, 0x40000, mapOptions));
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor2_32bpp, 0x80000, 0x40000, mapOptions));
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor2_2bpp, 0xC0000, 0x40000, mapOptions));
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor3_32bpp, 0x100000, 0x40000, mapOptions));
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor3_2bpp, 0x140000, 0x40000, mapOptions));
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor4_32bpp, 0x180000, 0x40000, mapOptions));
    CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::Cursor4_2bpp, 0x1C0000, 0x40000, mapOptions));
    CHECK(
        singleton().mapMemorySubRange(self, AmdReservedMemorySelector::PPLIBReserved, 0x200000, 0x100000, mapOptions));
    if (NRed::singleton().getAttributes().isRenoir()) {
        CHECK(singleton().mapMemorySubRange(self, AmdReservedMemorySelector::DMCUBReserved, 0x300000, 0x100000,
                                            mapOptions));
        return singleton().mapMemorySubRange(self, AmdReservedMemorySelector::ReserveVRAM, 0, 0x400000, mapOptions);
    }
    return singleton().mapMemorySubRange(self, AmdReservedMemorySelector::ReserveVRAM, 0, 0x300000, mapOptions);
#undef CHECK
}

static const AmdAsicBrandingTableEntry ravenBrandingTable[] = {
    {0x15DD, 0x81, "Radeon RX", "Vega 11"}, {0x15DD, 0x82, "Radeon RX", "Vega 8"},
    {0x15DD, 0x83, "Radeon RX", "Vega 8"},  {0x15DD, 0x84, "Radeon RX", "Vega 6"},
    {0x15DD, 0x85, "Radeon RX", "Vega 3"},  {0x15DD, 0x86, "Radeon RX", "Vega 11"},
    {0x15DD, 0x88, "Radeon RX", "Vega 8"},  {0x15DD, 0xC1, "Radeon RX", "Vega 11"},
    {0x15DD, 0xC2, "Radeon RX", "Vega 8"},  {0x15DD, 0xC3, "Radeon RX", "Vega 10"},
    {0x15DD, 0xC4, "Radeon RX", "Vega 8"},  {0x15DD, 0xC5, "Radeon RX", "Vega 3"},
    {0x15DD, 0xC6, "Radeon RX", "Vega 11"}, {0x15DD, 0xC8, "Radeon RX", "Vega 8"},
    {0x15DD, 0xC9, "Radeon RX", "Vega 11"}, {0x15DD, 0xCA, "Radeon RX", "Vega 8"},
    {0x15DD, 0xCB, "Radeon RX", "Vega 3"},  {0x15DD, 0xCC, "Radeon RX", "Vega 6"},
    {0x15DD, 0xCE, "Radeon RX", "Vega 3"},  {0x15DD, 0xCF, "Radeon RX", "Vega 3"},
    {0x15DD, 0xD0, "Radeon RX", "Vega 10"}, {0x15DD, 0xD1, "Radeon RX", "Vega 8"},
    {0x15DD, 0xD3, "Radeon RX", "Vega 11"}, {0x15DD, 0xD5, "Radeon RX", "Vega 8"},
    {0x15DD, 0xD6, "Radeon RX", "Vega 11"}, {0x15DD, 0xD7, "Radeon RX", "Vega 8"},
    {0x15DD, 0xD8, "Radeon RX", "Vega 3"},  {0x15DD, 0xD9, "Radeon RX", "Vega 6"},
    {0x15DD, 0xE1, "Radeon RX", "Vega 3"},  {0x15DD, 0xE2, "Radeon RX", "Vega 3"},
    {"Radeon RX", "Raven Graphics"},
};

static const AmdAsicBrandingTableEntry picassoBrandingTable[] = {
    {0x15D8, 0x00, "Radeon RX", "Vega 8 WS"}, {0x15D8, 0x91, "Radeon RX", "Vega 3"},
    {0x15D8, 0x92, "Radeon RX", "Vega 3"},    {0x15D8, 0x93, "Radeon RX", "Vega 1"},
    {0x15D8, 0xA1, "Radeon RX", "Vega 10"},   {0x15D8, 0xA2, "Radeon RX", "Vega 8"},
    {0x15D8, 0xA3, "Radeon RX", "Vega 6"},    {0x15D8, 0xA4, "Radeon RX", "Vega 3"},
    {0x15D8, 0xB1, "Radeon RX", "Vega 10"},   {0x15D8, 0xB2, "Radeon RX", "Vega 8"},
    {0x15D8, 0xB3, "Radeon RX", "Vega 6"},    {0x15D8, 0xB4, "Radeon RX", "Vega 3"},
    {0x15D8, 0xC1, "Radeon RX", "Vega 10"},   {0x15D8, 0xC2, "Radeon RX", "Vega 8"},
    {0x15D8, 0xC3, "Radeon RX", "Vega 6"},    {0x15D8, 0xC4, "Radeon RX", "Vega 3"},
    {0x15D8, 0xC5, "Radeon RX", "Vega 3"},    {0x15D8, 0xC8, "Radeon RX", "Vega 11"},
    {0x15D8, 0xC9, "Radeon RX", "Vega 8"},    {0x15D8, 0xCA, "Radeon RX", "Vega 11"},
    {0x15D8, 0xCB, "Radeon RX", "Vega 8"},    {0x15D8, 0xCC, "Radeon RX", "Vega 3"},
    {0x15D8, 0xCE, "Radeon RX", "Vega 3"},    {0x15D8, 0xCF, "Radeon RX", "Vega 3"},
    {0x15D8, 0xD1, "Radeon RX", "Vega 10"},   {0x15D8, 0xD2, "Radeon RX", "Vega 8"},
    {0x15D8, 0xD3, "Radeon RX", "Vega 6"},    {0x15D8, 0xD4, "Radeon RX", "Vega 3"},
    {0x15D8, 0xD8, "Radeon RX", "Vega 11"},   {0x15D8, 0xD9, "Radeon RX", "Vega 8"},
    {0x15D8, 0xDA, "Radeon RX", "Vega 11"},   {0x15D8, 0xDB, "Radeon RX", "Vega 8"},
    {0x15D8, 0xDC, "Radeon RX", "Vega 3"},    {0x15D8, 0xDD, "Radeon RX", "Vega 3"},
    {0x15D8, 0xDE, "Radeon RX", "Vega 3"},    {0x15D8, 0xDF, "Radeon RX", "Vega 3"},
    {0x15D8, 0xE1, "Radeon RX", "Vega 11"},   {0x15D8, 0xE2, "Radeon RX", "Vega 9"},
    {0x15D8, 0xE3, "Radeon RX", "Vega 3"},    {0x15D8, 0xE4, "Radeon RX", "Vega 3"},
    {"Radeon RX", "Picasso Graphics"},
};

static const AmdAsicBrandingTableEntry renoirBrandingTable[] = {
    {0x1636, 0xD1, "Radeon Pro", "Graphics"},
    {0x1636, 0xD3, "Radeon Pro", "Graphics"},
    {"Radeon RX", "Renoir Graphics"},
};

const AmdAsicBrandingTableEntry* X6000FB::getGpuBrandingNameListRaven(const void*) { return ravenBrandingTable; }

const AmdAsicBrandingTableEntry* X6000FB::getGpuBrandingNameListPicasso(const void*) { return picassoBrandingTable; }

const AmdAsicBrandingTableEntry* X6000FB::getGpuBrandingNameListRenoir(const void*) { return renoirBrandingTable; }

IOReturn X6000FB::dummyIOReturnSuccess() { return kIOReturnSuccess; }

IOReturn X6000FB::getTriageHardwareDataRV(void*, const UInt32 fbIndex, void* const triageData)
{
    auto& bufferPointer = getMember<char*>(triageData, 0x0);
    auto& bufferSize    = getMember<UInt32>(triageData, 0x8);

    if (bufferSize < 2) { return kIOReturnNoResources; }
    if (fbIndex >= 4) { return kIOReturnSuccess; }

    const auto odmOptcInputGlobalControl = NRed::singleton().readReg32(DCN_BASE_2 + 0x1ACA + (0x10 * fbIndex));
    const auto otgMasterEn               = NRed::singleton().readReg32(DCN_BASE_2 + 0x1B5F + (0x80 * fbIndex));
    const auto hubpClkControl            = NRed::singleton().readReg32(DCN_BASE_2 + 0x567 + (0xC4 * fbIndex));
    const auto digBeEnControl            = NRed::singleton().readReg32(DCN_BASE_2 + 0x20B0 + (0x100 * fbIndex));

    const auto chars = snprintf(bufferPointer, bufferSize, "%x %x %x %x", odmOptcInputGlobalControl, otgMasterEn,
                                hubpClkControl, digBeEnControl);
    if (chars < 0) { return kIOReturnError; }
    const auto realChars = static_cast<UInt32>(chars) > bufferSize ? bufferSize : static_cast<UInt32>(chars);

    bufferSize    -= realChars;
    bufferPointer += realChars;

    return kIOReturnSuccess;
}

IOReturn X6000FB::getTriageHardwareDataRN(void*, const UInt32 fbIndex, void* const triageData)
{
    auto& bufferPointer = getMember<char*>(triageData, 0x0);
    auto& bufferSize    = getMember<UInt32>(triageData, 0x8);

    if (bufferSize < 2) { return kIOReturnNoResources; }
    if (fbIndex >= 4) { return kIOReturnSuccess; }

    const auto odmOptcInputGlobalControl = NRed::singleton().readReg32(DCN_BASE_2 + 0x1ACA + (0x10 * fbIndex));
    const auto otgMasterEn               = NRed::singleton().readReg32(DCN_BASE_2 + 0x1B5C + (0x80 * fbIndex));
    const auto hubpClkControl            = NRed::singleton().readReg32(DCN_BASE_2 + 0x5F4 + (0xDC * fbIndex));
    const auto digBeEnControl            = NRed::singleton().readReg32(DCN_BASE_2 + 0x20B0 + (0x100 * fbIndex));

    const auto chars = snprintf(bufferPointer, bufferSize, "%x %x %x %x", odmOptcInputGlobalControl, otgMasterEn,
                                hubpClkControl, digBeEnControl);
    if (chars < 0) { return kIOReturnError; }
    const auto realChars = static_cast<UInt32>(chars) > bufferSize ? bufferSize : static_cast<UInt32>(chars);

    bufferSize    -= realChars;
    bufferPointer += realChars;

    return kIOReturnSuccess;
}

UInt32 X6000FB::wrapControllerPowerUp(void* const self)
{
    auto& m_flags  = getMember<UInt8>(self, 0x5F18);
    auto  send     = (m_flags & 2) == 0;
    m_flags       |= 4;    // All framebuffers enabled
    auto ret       = FunctionCast(wrapControllerPowerUp, singleton().orgControllerPowerUp)(self);
    if (send) { singleton().orgMessageAccelerator(self, IOFBRequestControllerEnabled, nullptr, nullptr, nullptr); }
    // 加速器服务此时已发布，补一次 GL 渲染器路由覆盖
    NRed::singleton().publishGLBundleName();
    // framebuffer 上电：把 DCN 侧音频管线（DTO / Azalia endpoint / AFMT / DP_SEC）配起来
    NRedAudio::singleton().onControllerPowerUp();
    return ret;
}

IOReturn X6000FB::wrapReportCapabilitiesLinkInfo(void* const self)
{
    const auto ret = FunctionCast(wrapReportCapabilitiesLinkInfo, singleton().orgReportCapabilitiesLinkInfo)(self);
    NRedAudio::singleton().onLinkCapabilitiesReported();
    return ret;
}

IOReturn X6000FB::wrapFramebufferStart(IOService* const self, IOService* const provider)
{
    using orig_t = IOReturn (*)(IOService*, IOService*);
    auto orig = reinterpret_cast<orig_t>(singleton().orgFramebufferStart);
    auto* s0 = OSString::withCString("fb-entered");
    if (s0 != nullptr) { self->setProperty("NRedEDIDStage", s0); s0->release(); }
    IOReturn r = orig(self, provider);

    // 自身已有 EDID 才能按厂商/型号匹配，绝不盲覆盖（外屏不能被内屏 EDID 污染）
    auto* own = OSDynamicCast(OSData, self->getProperty("IODisplayEDID"));
    if (own == nullptr || own->getLength() < 12) {
        auto* s = OSString::withCString("fb-no-own-edid");
        if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
        return r;
    }

    IOService* dev = provider;
    while (dev != nullptr && OSDynamicCast(IOPCIDevice, dev) == nullptr) { dev = dev->getProvider(); }
    if (dev == nullptr) {
        auto* s = OSString::withCString("fb-no-pci");
        if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
        return r;
    }

    const UInt8* ob = static_cast<const UInt8*>(own->getBytesNoCopy());
    if (ob == nullptr) {
        auto* s = OSString::withCString("fb-no-edid-bytes");
        if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
        return r;
    }
    char key[64];
    for (int i = 0; i < 10; ++i) {
        snprintf(key, sizeof(key), "AAPL%02d,override-no-connect", i);
        auto* d = OSDynamicCast(OSData, dev->getProperty(key));
        if (d == nullptr || d->getLength() < 12) { continue; }
        const UInt8* eb = static_cast<const UInt8*>(d->getBytesNoCopy());
        if (eb == nullptr) { continue; }
        // 已经就是修后版本则跳过（避免重复覆盖）
        if (own->getLength() == d->getLength()) {
            bool same = true;
            for (size_t k = 0; k < d->getLength(); ++k) { if (ob[k] != eb[k]) { same = false; break; } }
            if (same) { continue; }
        }
        // EDID bytes 8..11 = manufacturer + product code
        if (ob[8] != eb[8] || ob[9] != eb[9] || ob[10] != eb[10] || ob[11] != eb[11]) { continue; }
        self->setProperty("IODisplayEDID", d);
        auto* s = OSString::withCString("fb-applied");
        if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
        return r;
    }

    auto* s = OSString::withCString("fb-no-match");
    if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
    return r;
}

IOReturn X6000FB::wrapDisplayStart(IOService* const self, IOService* const provider)
{
    using orig_t = IOReturn (*)(IOService*, IOService*);
    auto orig = reinterpret_cast<orig_t>(singleton().orgDisplayStart);
    auto* s0 = OSString::withCString("disp-entered");
    if (s0 != nullptr) { self->setProperty("NRedEDIDStage", s0); s0->release(); }

    // 只 hook 了 AppleBacklightDisplay（内屏），外屏 AppleDisplay 不走这里
    IOService* pci = nullptr;
    for (IOService* cur = provider; cur != nullptr && pci == nullptr; cur = cur->getProvider()) {
        pci = OSDynamicCast(IOPCIDevice, cur);
    }
    if (pci == nullptr) {
        auto* s = OSString::withCString("disp-no-pci");
        if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
        return orig(self, provider);
    }

    // 取硬件 EDID 的厂商/型号做匹配依据
    auto* own = OSDynamicCast(OSData, self->getProperty("IODisplayEDID"));
    const UInt8* ob = (own != nullptr && own->getLength() >= 12)
                      ? static_cast<const UInt8*>(own->getBytesNoCopy()) : nullptr;
    if (ob == nullptr) {
        auto* s = OSString::withCString("disp-no-own-edid");
        if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
    }

    char key[64];
    OSData* hit = nullptr;
    for (int i = 0; i < 10; ++i) {
        snprintf(key, sizeof(key), "AAPL%02d,override-no-connect", i);
        auto* d = OSDynamicCast(OSData, pci->getProperty(key));
        if (d == nullptr || (d->getLength() != 128 && d->getLength() != 256)) { continue; }
        if (ob != nullptr) {
            const UInt8* eb = static_cast<const UInt8*>(d->getBytesNoCopy());
            if (eb != nullptr && (ob[8] != eb[8] || ob[9] != eb[9] || ob[10] != eb[10] || ob[11] != eb[11])) { continue; }
        }
        hit = d;
        break;
    }
    if (hit == nullptr) {
        auto* s = OSString::withCString("disp-no-key");
        if (s != nullptr) { self->setProperty("NRedEDIDStage", s); s->release(); }
        return orig(self, provider);
    }

    // IODisplay::start 会优先读本节点属性，因此必须在 orig 之前写入
    self->setProperty("IODisplayEDID", hit);
    if (provider != nullptr) { provider->setProperty("IODisplayEDID", hit); }
    auto* s2 = OSString::withCString("disp-applied");
    if (s2 != nullptr) { self->setProperty("NRedEDIDStage", s2); s2->release(); }
    return orig(self, provider);
}

void X6000FB::wrapDpReceiverPowerCtrl(void* const link, const bool powerOn)
{
    FunctionCast(wrapDpReceiverPowerCtrl, singleton().orgDpReceiverPowerCtrl)(link, powerOn);
    if (powerOn) { IOSleep(250); }
}

void* X6000FB::wrapCreateObjectInfo(void* const helper, const UInt32 tableOffset)
{
    const auto ret = FunctionCast(wrapCreateObjectInfo, singleton().orgCreateObjectInfo)(helper, tableOffset);
    if (ret == nullptr) { return ret; }

    const auto infoTable = getMember<DispObjInfoTableV1*>(ret, 0x28);
    const auto n         = infoTable->pathCount;
    for (UInt8 i = 0, j = 0; i < n; i++) {
        // Skip invalid device tags
        if (infoTable->paths[i].devTag == 0) { infoTable->pathCount--; }
        else {
            infoTable->paths[j++] = infoTable->paths[i];
        }
    }

    return ret;
}

static UInt32 getTableOffset(const AmdAtomFwHelper* const biosHelper, const UInt32 index)
{
    const auto romTableOffset = static_cast<const UInt16*>(biosHelper->getImage(ATOM_ROM_TABLE_PTR, sizeof(UInt16)));
    if (romTableOffset == nullptr) { return 0; }
    const auto mdtOffset =
        static_cast<const UInt16*>(biosHelper->getImage(*romTableOffset + ATOM_ROM_DATA_PTR, sizeof(UInt32)));
    if (mdtOffset == nullptr) { return 0; }
    const auto mdt =
        static_cast<const UInt8*>(biosHelper->getImage(*mdtOffset, /*sizeof(atom_master_data_table_v2_1)*/ 0x4A));
    if (mdt == nullptr) { return 0; }
    return reinterpret_cast<const UInt16*>(mdt + sizeof(ATOMCommonTableHeader))[index];
}

AmdAtomVramInfo* X6000FB::wrapCreateVramInfo(AmdAtomFwHelper* const biosHelper, const UInt32 tableOffset)
{
    if (biosHelper == nullptr || tableOffset != 0) {
        return FunctionCast(wrapCreateVramInfo, singleton().orgCreateVramInfo)(biosHelper, tableOffset);
    }
    return AmdAtomVramInfoIGP::createVramInfoIGP(biosHelper, getTableOffset(biosHelper, 0x1E));
}

IOReturn X6000FB::wrapPopulateVramInfo(AmdAtomVramInfo* const self, AtomFirmwareInfo& fwInfo)
{ return self->populateVramInfo(fwInfo); }

IOReturn X6000FB::wrapGetVendorInfo(const void* const self, AGDCVendorInfo_t* const vendorInfo,
                                    const size_t sizeofVendorInfo)
{
    const auto ret = FunctionCast(wrapGetVendorInfo, singleton().orgGetVendorInfo)(self, vendorInfo, sizeofVendorInfo);
    if (ret == kIOReturnSuccess) [[likely]] { vendorInfo->VendorClass = kAGDCVendorClassIntegratedGPU; }
    return ret;
}

// Hack
class AppleACPIPlatformExpert : IOACPIPlatformExpert
{
    friend class X6000FB;
};

size_t X6000FB::readVfctAtomBiosImage(void* const self, UInt8* const buffer, const size_t bufferSize, const bool strict)
{
    const auto pciDevice = getMember<IOPCIDevice*>(self, 0x28);

    const auto expert = static_cast<AppleACPIPlatformExpert*>(pciDevice->getPlatform());
    if (expert == nullptr) [[unlikely]] { return 0; }

    const auto vfctData = expert->getACPITableData("VFCT", 0);
    if (vfctData == nullptr) [[unlikely]] { return 0; }

    const auto vfct = static_cast<const VFCT*>(vfctData->getBytesNoCopy());
    if (vfct == nullptr) [[unlikely]] { return 0; }

    if (sizeof(VFCT) > vfctData->getLength()) [[unlikely]] { return 0; }

    const auto deviceID = pciDevice->extendedConfigRead16(kIOPCIConfigDeviceID);
    const auto vendor   = pciDevice->extendedConfigRead16(kIOPCIConfigVendorID);
    const auto busNum   = pciDevice->getBusNumber();
    const auto devNum   = pciDevice->getDeviceNumber();
    const auto devFunc  = pciDevice->getFunctionNumber();

    for (auto offset = vfct->vbiosImageOffset; offset < vfctData->getLength();) {
        auto vHdr =
            static_cast<const GOPVideoBIOSHeader*>(vfctData->getBytesNoCopy(offset, sizeof(GOPVideoBIOSHeader)));
        if (vHdr == nullptr) [[unlikely]] { return 0; }

        const auto vContent =
            static_cast<const UInt8*>(vfctData->getBytesNoCopy(offset + sizeof(GOPVideoBIOSHeader), vHdr->imageLength));
        if (vContent == nullptr) [[unlikely]] { return 0; }

        offset += sizeof(GOPVideoBIOSHeader) + vHdr->imageLength;

        if (vHdr->imageLength != 0 && vHdr->imageLength <= bufferSize
            && (!strict || (vHdr->pciBus == busNum && vHdr->pciDevice == devNum && vHdr->pciFunction == devFunc))
            && vHdr->vendorID == vendor && vHdr->deviceID == deviceID) [[likely]]
        {
            if (singleton().validateAtomBiosImage(self, const_cast<UInt8*>(vContent), vHdr->imageLength)) [[likely]] {
                memcpy(buffer, vContent, vHdr->imageLength);
                return vHdr->imageLength;
            }
            else {
                SYSLOG("X6000FB", "BIOS Validation Failed - Reading from VFCT.");
            }
        }
        else {
            SYSLOG("NRed",
                   "VFCT image does not match, is empty or too long (pciBus: 0x%X pciDevice: 0x%X pciFunction: 0x%X "
                   "vendorID: 0x%X deviceID: 0x%X imageLength: 0x%X).",
                   vHdr->pciBus, vHdr->pciDevice, vHdr->pciFunction, vHdr->vendorID, vHdr->deviceID, vHdr->imageLength);
        }
    }

    SYSLOG("NRed", "VFCT table present but broken.");
    return 0;
}

size_t X6000FB::readVramAtomBiosImage(void* const self, UInt8* const buffer, const size_t bufferSize)
{
    const auto pciDevice = getMember<IOPCIDevice*>(self, 0x28);

    const auto bar0 =
        pciDevice->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapWriteCombineCache | kIOMapAnywhere);
    if (bar0 == nullptr) [[unlikely]] { return 0; }

    if (bar0->getLength() == 0) [[unlikely]] {
        bar0->release();
        return 0;
    }

    const auto fb = reinterpret_cast<UInt8*>(bar0->getVirtualAddress());

    if (singleton().validateAtomBiosImage(self, fb, bufferSize)) [[likely]] {
        memcpy(buffer, fb, bufferSize);
        bar0->release();
        return bufferSize;
    }

    SYSLOG("X6000FB", "BIOS Validation Failed - Reading from VRAM.");
    bar0->release();
    return 0;
}

// TODO: See `amdgpu_device_need_post`, `amdgpu_get_bios_dgpu`, `amdgpu_get_bios_apu`.
IOReturn X6000FB::readAtomBios(void* const self)
{
    auto& biosImage = getMember<UInt8[0x10000]>(self, 0x48);
    auto  size      = singleton().readEfiAtomBiosImage(self, biosImage, sizeof(biosImage));
    if (size == 0) [[likely]] {
        size = readVfctAtomBiosImage(self, biosImage, sizeof(biosImage));
        if (size == 0) [[unlikely]] {
            size = readVramAtomBiosImage(self, biosImage, sizeof(biosImage));
            if (size == 0) [[unlikely]] {
                size = singleton().readPciAtomBiosImage(self, biosImage, sizeof(biosImage));
                if (size == 0) [[likely]] {
                    size = readVfctAtomBiosImage(self, biosImage, sizeof(biosImage), false);
                    if (size == 0) [[unlikely]] { return kIOReturnInternalError; }
                }
                else if (!singleton().validateAtomBiosImage(self, biosImage, sizeof(biosImage))) [[unlikely]] {
                    SYSLOG("X6000FB", "BIOS Validation Failed - Reading from PCI Device.");
                    return kIOReturnInternalError;
                }
            }
        }
    }
    getMember<size_t>(self, 0x10048) = size;
    return kIOReturnSuccess;
}

AmdAtomPspDirectory* X6000FB::wrapCreatePspDirectory(AmdAtomFwHelper* const biosHelper, const UInt32 tableOffset)
{
    if (biosHelper == nullptr || tableOffset != 0) {
        return FunctionCast(wrapCreatePspDirectory, singleton().orgCreatePspDirectory)(biosHelper, tableOffset);
    }
    return AmdAtomPspDirectoryDummy::create();
}
