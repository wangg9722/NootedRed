// Master Logic
//
// Copyright © 2022-2025 ChefKiss. Licensed under the Thou Shalt Not Profit License version 1.5.
// See LICENSE for details.

#include <AGDP.hpp>
#include <AppleGFXHDA.hpp>
#include <Backlight.hpp>
#include <DebugEnabler.hpp>
#include <DriverInjector.hpp>
#include <GPUDriversAMD/ATOMBIOS.hpp>
#include <GPUDriversAMD/CAIL/Result.hpp>
#include <GPUDriversAMD/RavenIPOffset.hpp>
#include <GPUDriversAMD/SMU.hpp>
#include <GPUDriversAMD/TTL/SWIP/SMU.hpp>
#include <HWLibs.hpp>
#include <UserMtlShaderEngine.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_devinfo.hpp>
#include <Headers/kern_iokit.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOTypes.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <Kexts.hpp>
#include <NRed.hpp>
#include <PenguinWizardry/RuntimeMC.hpp>
#include <Regs/GC.hpp>
#include <Regs/NBIO.hpp>
#include <Regs/SMU.hpp>
#include <NRedAudio.hpp>
#include <UserSurfaceSync.hpp>
#include <UserVideoDecode.hpp>
#include <VCN.hpp>
#include <X5000.hpp>
#include <X6000FB.hpp>
#include <kern/clock.h>
#include <libkern/OSTypes.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/i386/vm_types.h>

static NRed moduleInstance;

NRed& NRed::singleton() { return moduleInstance; }

void NRed::init()
{
    SYSLOG("NRed", "|-----------------------------------------------------------------|");
    SYSLOG("NRed", "| Copyright 2022-2025 ChefKiss.                                   |");
    SYSLOG("NRed", "| If you've paid for this, you've been scammed. Ask for a refund! |");
    SYSLOG("NRed", "| Do not support tonymacx86. Support us, we truly care.           |");
    SYSLOG("NRed", "| Change the world for the better.                                |");
    SYSLOG("NRed", "|-----------------------------------------------------------------|");

    Backlight::singleton().init();
    VCN::init();

    lilu.onKextLoadForce(&kextRadeonX6000Framebuffer);
    lilu.onKextLoadForce(&kextRadeonX5000HWLibs);
    lilu.onKextLoadForce(&kextRadeonX5000);
    lilu.onKextLoadForce(&kextAGDP);
    lilu.onKextLoadForce(&kextAppleGFXHDA);
    lilu.onKextLoadForce(&kextIOGraphicsFamily);

    lilu.onPatcherLoadForce(
        [](void* const, KernelPatcher& patcher)
        {
            singleton().processPatcher();
            // 必须在 processPatcher 之后：那里才按 deviceID 填好 Renoir/Cezanne 属性。
            UserSurfaceSync::init(patcher);
            UserVideoDecode::init(patcher);
            UserMtlShaderEngine::processPatcher(patcher);
            DriverInjector::singleton().processPatcher(patcher);
            PenguinWizardry::RuntimeMCManager::singleton().processPatcher(patcher);
        },
        nullptr);

    lilu.onKextLoadForce(
        nullptr, 0,
        [](void* const, KernelPatcher& patcher, const size_t id, const mach_vm_address_t slide, const size_t size)
        {
            AGDP::singleton().processKext(patcher, id, slide, size);
            Backlight::singleton().processKext(patcher, id, slide, size);
            DebugEnabler::singleton().processKext(patcher, id, slide, size);
            X6000FB::singleton().processKext(patcher, id, slide, size);
            singleton().patchDisplayModeRefresh(patcher, id, slide, size);
            AppleGFXHDA::singleton().processKext(patcher, id, slide, size);
            X5000HWLibs::singleton().processKext(patcher, id, slide, size);
            VCN::processKext(patcher, id, slide, size);
            X5000::singleton().processKext(patcher, id, slide, size);
        },
        nullptr);
}

void NRed::hwLateInit()
{
    if (this->rmmio != nullptr) { return; }

    this->iGPU->setMemoryEnable(true);
    this->iGPU->setBusMasterEnable(true);

    this->rmmio =
        this->iGPU->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5, kIOMapInhibitCache | kIOMapAnywhere);
    PANIC_COND(this->rmmio == nullptr || this->rmmio->getLength() == 0, "NRed", "Failed to map RMMIO");
    this->rmmioPtr = reinterpret_cast<volatile UInt32*>(this->rmmio->getVirtualAddress());

    this->fbOffset    = static_cast<UInt64>(this->readReg32(GC_BASE_0 + MC_VM_FB_OFFSET) & 0xFFFFFF) << 24;
    this->devRevision = (this->readReg32(NBIO_BASE_2 + RCC_DEV0_EPF0_STRAP0) & RCC_DEV0_EPF0_STRAP0_ATI_REV_ID_MASK)
                        >> RCC_DEV0_EPF0_STRAP0_ATI_REV_ID_SHIFT;

    if (this->attributes.isRenoir()) {
        if (!this->attributes.isGreenSardine() && this->devRevision == 0 && this->pciRevision >= 0x80
            && this->pciRevision <= 0x84)
        {
            this->attributes.setRenoirE();
        }
    }
    else {
        if (this->devRevision >= 0x8) {
            this->attributes.setRaven2();
            this->enumRevision = 0x79;
        }
        else if (this->attributes.isPicasso()) {
            this->enumRevision = 0x41;
        }
        else if (this->devRevision == 1) {
            this->enumRevision = 0x20;
        }
        else {
            this->enumRevision = 0x1;
        }
    }

    DBGLOG("NRed", "deviceID = 0x%X", this->deviceID);
    DBGLOG("NRed", "pciRevision = 0x%X", this->pciRevision);
    DBGLOG("NRed", "fbOffset = 0x%llX", this->fbOffset);
    DBGLOG("NRed", "devRevision = 0x%X", this->devRevision);
    DBGLOG("NRed", "isPicasso = %s", this->attributes.isPicasso() ? "true" : "false");
    DBGLOG("NRed", "isRaven2 = %s", this->attributes.isRaven2() ? "true" : "false");
    DBGLOG("NRed", "isRenoir = %s", this->attributes.isRenoir() ? "true" : "false");
    DBGLOG("NRed", "isGreenSardine = %s", this->attributes.isGreenSardine() ? "true" : "false");
    DBGLOG("NRed", "enumRevision = 0x%X", this->enumRevision);
}

void NRed::processPatcher()
{
    const auto devInfo = DeviceInfo::create();
    assert(devInfo != nullptr);

    devInfo->processSwitchOff();

    PANIC_COND(devInfo->videoBuiltin == nullptr, "NRed", "No iGPU detected by Lilu");
    this->iGPU = OSDynamicCast(IOPCIDevice, devInfo->videoBuiltin);
    PANIC_COND(WIOKit::readPCIConfigValue(this->iGPU, WIOKit::kIOPCIConfigVendorID) != WIOKit::VendorID::ATIAMD, "NRed",
               "iGPU is not an AMD one");

    WIOKit::renameDevice(this->iGPU, "IGPU");
    WIOKit::awaitPublishing(this->iGPU);
    UInt8 builtInBytes[] = {0x00};
    this->iGPU->setProperty("built-in", builtInBytes, sizeof(builtInBytes));
    char slotNameBytes[] = "built-in";
    this->iGPU->setProperty("AAPL,slot-name", slotNameBytes, sizeof(slotNameBytes));
    char hdaGfxBytes[] = "onboard-1";
    this->iGPU->setProperty("hda-gfx", hdaGfxBytes, sizeof(hdaGfxBytes));

    this->deviceID = static_cast<UInt16>(WIOKit::readPCIConfigValue(this->iGPU, WIOKit::kIOPCIConfigDeviceID));
    switch (this->deviceID) {
        case 0x15D8: {
            this->attributes.setPicasso();
        } break;
        case 0x15DD: {
        } break;
        case 0x164C:
        case 0x1636: {
            this->attributes.setRenoir();
            this->enumRevision = 0x91;
        } break;
        case 0x15E7: {
            this->attributes.setRenoir();
            this->attributes.setGreenSardine();
            this->enumRevision = 0xA1;
        } break;
        case 0x1638: {
            // Cezanne：与 Renoir 共用 GCN 后端与固件格式，但 VCN 记账/复位时序需单独标记，
            // 供 VCN 层按型号选择修复路径（见 VCN::init 的 vcnRepairPlatform）。
            this->attributes.setRenoir();
            this->attributes.setGreenSardine();
            this->attributes.setCezanne();
            this->enumRevision = 0xA1;
        } break;
        default: PANIC("NRed", "Unknown device ID: 0x%X", this->deviceID);
    }
    this->pciRevision = static_cast<UInt8>(WIOKit::readPCIConfigValue(this->iGPU, WIOKit::kIOPCIConfigRevisionID));

    char name[128];
    for (size_t i = 0, ii = 0; i < devInfo->videoExternal.size(); i++) {
        auto device = OSDynamicCast(IOPCIDevice, devInfo->videoExternal[i].video);
        if (device == nullptr) { continue; }

        snprintf(name, arrsize(name), "GFX%zu", ii++);
        WIOKit::renameDevice(device, name);
        WIOKit::awaitPublishing(device);
    }

    DeviceInfo::deleter(devInfo);

    // GL-on-Metal 路由：尽早发布到 iGPU 设备属性上（加速器若读 provider 属性即可命中）
    this->publishGLBundleName();
}

void NRed::publishGLBundleName()
{
    if (!checkKernelArgument("-NRedGLMetal")) { return; }
    if (this->iGPU == nullptr) { return; }

    static const char glName[] = "AppleMetalOpenGLRenderer";

    // 1) 设备树/provider 属性：部分 Accelerator 实现启动时读 provider 上的同名属性
    this->iGPU->setProperty("IOGLBundleName", glName);

    // 2) 覆盖已经发布的 IOAccelerator 服务（GLEngine 真正读取的属性在该服务上）
    size_t hits = 0;
    auto   it   = IORegistryIterator::iterateOver(this->iGPU, gIOServicePlane, kIORegistryIterateRecursively);
    if (it != nullptr) {
        while (auto svc = OSDynamicCast(IOService, it->getNextObject())) {
            if (svc->metaCast("IOAccelerator")) {
                svc->setProperty("IOGLBundleName", glName);
                hits++;
            }
        }
        it->release();
    }

    // Release 下 DBGLOG 被编译成空语句，这里若直接取属性会变成"只写不读"的死存储
    // （clang analyzer: Value stored to 'cur' is never read）。
    const auto* cur = OSDynamicCast(OSString, this->iGPU->getProperty("IOGLBundleName"));
    DBGLOG("NRed", "GLMetal: provider=%s accelerators=%zu", cur != nullptr ? cur->getCStringNoCopy() : "?", hits);
    (void)cur;
    this->setProp32("NRedGLMetalApplied", static_cast<UInt32>(hits));
}

void NRed::setProp32(const char* const key, const UInt32 value) const { this->iGPU->setProperty(key, value, 32); }

UInt32 NRed::readReg32(const UInt32 reg) const
{
    if (!this->isMmioReady()) { return 0xFFFFFFFFu; }
    if ((reg * sizeof(UInt32)) < this->rmmio->getLength()) { return this->rmmioPtr[reg]; }
    else {
        this->rmmioPtr[PCIE_INDEX2] = reg;
        return this->rmmioPtr[PCIE_DATA2];
    }
}

void NRed::writeReg32(const UInt32 reg, const UInt32 value) const
{
    if (!this->isMmioReady()) { return; }

    if ((reg * sizeof(UInt32)) < this->rmmio->getLength()) { this->rmmioPtr[reg] = value; }
    else {
        this->rmmioPtr[PCIE_INDEX2] = reg;
        this->rmmioPtr[PCIE_DATA2]  = value;
    }
}

// ---- eDP/内屏 mode 表 refreshRate 缺失修复 ----
// Apple 的 AMDFramebuffer 在内屏路径构造 IODisplayModeInformation 时 refreshRate 恒为 0
// （外屏同 GPU 同驱动则正常报 60）。CoreDisplay 据此算不出刷新率，WindowServer 只能用
// timer 兜底再跑一遍全量合成，实测占主线程 24.7% 样本。这里在原函数返回后按当前像素时钟
// 补算真实刷新率，写回 fixed 16.16 格式。
static mach_vm_address_t origGetInfoForMode{0};
static mach_vm_address_t origGetTimingInfo{0};
static bool gModeRefreshReported{false};
static bool gModeTimingReported{false};

static UInt32 nredComputeRefreshFixed(IOFramebuffer* const self)
{
    UInt32 clock = 0;
    UInt32 count = 0;
    if (auto* const n = OSDynamicCast(OSNumber, self->getProperty("IOFBCurrentPixelClock")))
    { clock = n->unsigned32BitValue(); }
    if (auto* const n = OSDynamicCast(OSNumber, self->getProperty("IOFBCurrentPixelCountReal")))
    { count = n->unsigned32BitValue(); }
    if (clock != 0 && count != 0) {
        const UInt32 hz = clock / count;
        if (hz >= 20 && hz <= 240) { return hz << 16; }
    }
    // 算不出来就返回 0（= 不知道）：宁可保持原生值，也不用写死的 60Hz 谎报。
    return 0;
}

static IOReturn wrapGetInformationForDisplayMode(IOFramebuffer* const self, const IODisplayModeID mode,
                                                 IODisplayModeInformation* const info)
{
    const IOReturn ret = FunctionCast(wrapGetInformationForDisplayMode, origGetInfoForMode)(self, mode, info);
    if (ret == kIOReturnSuccess && info != nullptr && info->refreshRate == 0) {
        const UInt32 fixed = nredComputeRefreshFixed(self);
        if (fixed != 0) {
            info->refreshRate = fixed;
            if (!gModeRefreshReported) {
                gModeRefreshReported = true;
                NRed::singleton().setProp32("NRedModeRefreshFixed", 1);
            }
        }
    }
    return ret;
}

// 这条 hook 只修 pixelClock == 0（CoreDisplay 据此算不出时序）；算出的 hz 仅作为
// NRedModeTimingFixed 观测属性，不改写 info 的其它字段。
static IOReturn wrapGetTimingInfoForDisplayMode(IOFramebuffer* const self, const IODisplayModeID mode,
                                               IOTimingInformation* const info)
{
    const IOReturn ret = FunctionCast(wrapGetTimingInfoForDisplayMode, origGetTimingInfo)(self, mode, info);
    if (ret == kIOReturnSuccess && info != nullptr && (info->flags & kIODetailedTimingValid) != 0) {
        auto& v2 = info->detailedInfo.v2;
        const UInt32 hTotal = v2.horizontalActive + v2.horizontalBlanking;
        const UInt32 vTotal = v2.verticalActive + v2.verticalBlanking;
        if (!gModeTimingReported) {
            gModeTimingReported = true;
            SYSLOG("NRed", "timing: mode=%d flags=0x%X clk=%llu hA=%u hB=%u vA=%u vB=%u", (int) mode, info->flags,
                   v2.pixelClock, v2.horizontalActive, v2.horizontalBlanking, v2.verticalActive, v2.verticalBlanking);
        }
        if (v2.pixelClock == 0) {
            if (auto* const n = OSDynamicCast(OSNumber, self->getProperty("IOFBCurrentPixelClock"))) {
                v2.pixelClock = n->unsigned64BitValue();
            }
        }
        if (hTotal != 0 && vTotal != 0 && v2.pixelClock != 0) {
            const UInt64 hz = (v2.pixelClock << 16) / (static_cast<UInt64>(hTotal) * vTotal);
            if (hz >= (20ULL << 16) && hz <= (240ULL << 16)) {
                NRed::singleton().setProp32("NRedModeTimingFixed", static_cast<UInt32>(hz));
            }
        }
    }
    return ret;
}

void NRed::patchDisplayModeRefresh(KernelPatcher& patcher, const size_t id, const mach_vm_address_t slide, const size_t size)
{
    if (!this->attributes.isRenoir()) { return; }

    // 符号取自 SystemKernelExtensions.kc 明文符号表（唯一实现，无 X5000 版本）：
    // _ZN35AMDRadeonX6000_AmdRadeonFramebuffer28getInformationForDisplayModeEiP24IODisplayModeInformation
    static const char* const infoSyms[] = {
        "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer28getInformationForDisplayModeEiP24IODisplayModeInformation",
    };
    static const char* const timingSyms[] = {
        "__ZN35AMDRadeonX6000_AmdRadeonFramebuffer27getTimingInfoForDisplayModeEiP19IOTimingInformation",
    };

    // 这个函数在每个 kext 回调里都会被调用，而两个符号只存在于 X6000 framebuffer kext。
    // 其它 kext 上查找失败是正常事件，必须 clearError()，否则会把错误态留给同一 kext
    // 后续的 patch（本项目其它失败路由都紧跟 clearError）。
    bool hooked = false;
    if (origGetInfoForMode == 0) {
        for (const auto sym : infoSyms) {
            KernelPatcher::RouteRequest request{sym, wrapGetInformationForDisplayMode, origGetInfoForMode};
            if (patcher.routeMultiple(id, &request, 1, slide, size)) {
                this->setProp32("NRedModeRefreshHook", 1);
                hooked = true;
                break;
            }
            patcher.clearError();
        }
    }
    if (origGetTimingInfo == 0) {
        for (const auto sym : timingSyms) {
            KernelPatcher::RouteRequest request{sym, wrapGetTimingInfoForDisplayMode, origGetTimingInfo};
            if (patcher.routeMultiple(id, &request, 1, slide, size)) {
                this->setProp32("NRedModeTimingHook", 1);
                hooked = true;
                break;
            }
            patcher.clearError();
        }
    }
    if (hooked) {
        SYSLOG("NRed", "mode refresh: eDP refreshRate fix installed");
    }
    // 其他 kext 上找不到该符号属正常，已清错后静默跳过。
}
