// 复用原生 VCN2 引擎和客户端，修正已核实的跨驱动调用。
#include <Headers/kern_api.hpp>
#include <Headers/kern_iokit.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/pci/IOPCIDevice.h>
#include <Kexts.hpp>
#include <NRed.hpp>
#include <PenguinWizardry/KernelVersion.hpp>
#include <VCN.hpp>
#include <VCNCapabilities.hpp>
#include <VCNKernelData.hpp>
#include <VCNKernelProfiles.hpp>
#include <kern/clock.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>

namespace
{

    static const char*      path = "/System/Library/Extensions/AMDRadeonX6000.kext/Contents/MacOS/AMDRadeonX6000";
    KernelPatcher::KextInfo x6000{"com.apple.kext.AMDRadeonX6000",  &path, 1, {true}, {},
                                  KernelPatcher::KextInfo::Unloaded};
    // 事件机的印章等待与复位判定在这里，是 X5000/X6000 两条路径共用的收敛点。
    static const char*      accelPath = "/System/Library/Extensions/IOAcceleratorFamily2.kext/Contents/MacOS/IOAcceleratorFamily2";
    KernelPatcher::KextInfo accelFam{"com.apple.iokit.IOAcceleratorFamily2", &accelPath, 1, {true}, {},
                                     KernelPatcher::KextInfo::Unloaded};
    bool                    requested{false}, has5000{false}, has6000{false}, hooks{false}, engineAllocated{false};
    bool                    loadAttempted{false}, loadCompleted{false};
    mach_vm_address_t       acceleratorStartOriginal{0};
    mach_vm_address_t       safeCastOriginal{0}, newSharedOriginal{0}, newClientOriginal{0}, newVideoOriginal{0};
    mach_vm_address_t       newVideo6000{0};
    mach_vm_address_t       clientStart5000{0}, clientStop5000{0}, clientStart6000{0}, clientStop6000{0};
    mach_vm_address_t       copy5000{0}, copy6000{0}, sml5000{0}, sml6000{0}, initHardwareOriginal{0};
    mach_vm_address_t       signalOriginal{0};
    mach_vm_address_t       waitStampOriginal{0};
    mach_vm_address_t       eventStampOriginal{0};
    // VCN2 复位 power-cycle 相关
    constexpr UInt32        kVCNDecChannel{8};    // eAMDAccelVideoChannel: 解码
    mach_vm_address_t       engineResetOriginal{0};
    mach_vm_address_t       releaseHardwareAddr{0};
    mach_vm_address_t       getHwChannelAddr{0};
    mach_vm_address_t       channelResetAddr{0};
    void*                   vcnEngine{nullptr};
    UInt32                  engineResets{0};
    UInt32                  submitSeen{0};
    bool                    engineResetHook{false};
    bool                    eventStampHooked{false};
    bool                    stormGuard{true};
    UInt32                  stampTimeouts{0}, stormEngages{0}, stormSkipped{0};
    UInt64                  stormUntil{0};
    void                    (*notifyAccess)(void*){nullptr};
    OSMetaClass*            engineClass{nullptr};
    OSMetaClass*            sharedClass{nullptr};
    OSMetaClass*            clientClass{nullptr};
    struct Pair
    {
        const OSMetaClass* oldClass{nullptr};
        const OSMetaClass* newClass{nullptr};
    };
    Pair                  pairs[4];
    constexpr const char* classes[] = {"AMDGraphicsAccelerator", "AMDAccelVideoContext", "AMDAccelChannel",
                                       "IAMDHWChannel"};
    constexpr unsigned    lengths[] = {37, 35, 30, 28};
    UInt32                hardwareInitCount{0};

    bool supported()
    {
        return requested && VCNCapabilities::rejection(NRed::singleton().getDeviceID(), currentKernelVersion()) == 0;
    }

    bool acceleratorStart(void* self, IOService* provider)
    {
        auto  original = reinterpret_cast<bool (*)(void*, IOService*)>(acceleratorStartOriginal);
        auto* pci      = OSDynamicCast(IOPCIDevice, provider);
        if (!supported() || !pci || WIOKit::readPCIConfigValue(pci, WIOKit::kIOPCIConfigVendorID) != 0x1002
            || WIOKit::readPCIConfigValue(pci, WIOKit::kIOPCIConfigDeviceID) != NRed::singleton().getDeviceID())
        {
            return original(self, provider);
        }
        bool expected = false;
        if (__atomic_compare_exchange_n(&loadAttempted, &expected, true, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            // 在驱动 start 内请求可选加载，避免插件库依赖和加载回调内的递归请求。
            const auto status   = OSKextLoadKextWithIdentifier("com.apple.kext.AMDRadeonX6000");
            const bool complete = status == kOSReturnSuccess && has5000 && has6000 && hooks;
            __atomic_store_n(&loadCompleted, complete, __ATOMIC_RELEASE);
            NRed::singleton().setProp32("NRedVCNNativeLoadStatus", static_cast<UInt32>(status));
            NRed::singleton().setProp32("NRedVCNNativeLoadReady", complete);
            SYSLOG("VCN", "native load status=0x%X prepared=%u", status, complete);
        }
        const auto result = original(self, provider);
        NRed::singleton().setProp32("NRedVCNAcceleratorStarted", result);
        if (!result && !engineAllocated) { __atomic_store_n(&loadCompleted, false, __ATOMIC_RELEASE); }
        return result;
    }

    template<typename T>
    bool resolve(KernelPatcher& patcher, size_t id, const char* name, T& target, mach_vm_address_t slide, size_t size)
    {
        target = reinterpret_cast<T>(patcher.solveSymbol(id, name, slide, size, true));
        patcher.clearError();
        if (!target) {
            SYSLOG("VCN", "missing symbol: %s", name);
            return false;
        }
        return true;
    }

    OSMetaClassBase* safeCast(const OSMetaClassBase* object, const OSMetaClass* target)
    {
        using Cast                             = OSMetaClassBase* (*)(const OSMetaClassBase*, const OSMetaClass*);
        auto                          original = reinterpret_cast<Cast>(safeCastOriginal);
        auto*                         result   = original(object, target);
        if (result || !object || !VCN::ready()) { return result; }
        for (const auto& pair : pairs) {
            const auto* alternative = target == pair.oldClass ? pair.newClass :
                                      target == pair.newClass ? pair.oldClass :
                                                                nullptr;
            if (!alternative) { continue; }
            result = original(object, alternative);
            if (result && result->getMetaClass()->getClassSize() >= target->getClassSize()) { return result; }
        }
        return nullptr;
    }

    bool verifyKernelABI(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size, bool old)
    {
        if (size < 16 || slide > ~mach_vm_address_t{0} - size) { return false; }
        const auto* guards = VCNKernelProfiles::guards(currentKernelVersion().major(), old);
        if (!guards) { return false; }
        static_assert(arrsize(VCNKernelData::Guards5000) == arrsize(VCNKernelData::Guards6000));
        mach_vm_address_t table{0};
        if (!resolve(patcher, id, old ? VCNKernelData::Table5000 : VCNKernelData::Table6000, table, slide, size)) {
            return false;
        }
        for (size_t i = 0; i < arrsize(VCNKernelData::Guards5000); ++i) {
            const auto& guard = guards[i];
            // __ZTV 的两个头部槽不属于对象地址点；先核对边界再读取指针和 getter。
            const auto offset = 2 * sizeof(void*) + guard.slot;
            if (offset > size - sizeof(void*) || table < slide || table - slide > size - sizeof(void*) - offset) {
                return false;
            }
            mach_vm_address_t target{0};
            memcpy(&target, reinterpret_cast<void*>(table + offset), sizeof(target));
            if (target < slide || target - slide >= size || guard.size > size - (target - slide)) { return false; }
            if (guard.target) {
                mach_vm_address_t expected{0};
                if (!resolve(patcher, id, guard.target, expected, slide, size) || target != expected) { return false; }
            }
            else if (!guard.code || !guard.size || memcmp(reinterpret_cast<void*>(target), guard.code, guard.size)) {
                return false;
            }
        }
        return true;
    }

    void* newShared()
    {
        if (VCN::allocated()) { return sharedClass->alloc(); }
        return reinterpret_cast<void* (*)()>(newSharedOriginal)();
    }
    void* newClient()
    {
        if (VCN::allocated()) { return clientClass->alloc(); }
        return reinterpret_cast<void* (*)()>(newClientOriginal)();
    }
    void* newVideo(void* self)
    {
        if (VCN::allocated()) { return reinterpret_cast<void* (*)(void*)>(newVideo6000)(self); }
        return reinterpret_cast<void* (*)(void*)>(newVideoOriginal)(self);
    }
    bool clientStart(void* self, void* provider)
    {
        auto address = VCN::allocated() ? clientStart5000 : clientStart6000;
        return reinterpret_cast<bool (*)(void*, void*)>(address)(self, provider);
    }
    void clientStop(void* self, void* provider)
    {
        auto address = VCN::allocated() ? clientStop5000 : clientStop6000;
        reinterpret_cast<void (*)(void*, void*)>(address)(self, provider);
    }
    UInt64 surfaceCopy(void* self, void* input, UInt64 size, void* event)
    {
        auto address = VCN::allocated() ? copy5000 : copy6000;
        return reinterpret_cast<UInt64 (*)(void*, void*, UInt64, void*)>(address)(self, input, size, event);
    }
    void* createSML(UInt32 configuration)
    {
        // GFX9 专用配置保留原生 GFX9 SML；其他配置使用含 VCN 描述的通用接口。
        if (VCN::ready() && (configuration & 0xFFF8FFFFU) != 0) {
            // 原生 X6000 的宽松掩码会选择 GFX10；最低位只用于选择通用构造器，不传入构造器。
            return reinterpret_cast<void* (*)(UInt32)>(sml6000)(configuration | 1U);
        }
        return reinterpret_cast<void* (*)(UInt32)>(sml5000)(configuration);
    }
    void signalWork(void* hardware)
    {
        if (VCN::allocated()) { notifyAccess(hardware); }
        else {
            reinterpret_cast<void (*)(void*)>(signalOriginal)(hardware);
        }
    }
    bool initHardware(void* self, UInt32 channel)
    {
        const auto result = reinterpret_cast<bool (*)(void*, UInt32)>(initHardwareOriginal)(self, channel);
        // 记下 VCN2 引擎实例：engineReset 只对这个对象做 power-cycle，其它引擎（GFX/SDMA）原样放行。
        if (self != nullptr) { vcnEngine = self; }
        NRed::singleton().setProp32("NRedVCNLastHardwareInit", result);
        auto count = __atomic_fetch_add(&hardwareInitCount, 1U, __ATOMIC_RELAXED);
        if (count < 16) { SYSLOG("VCN", "initHardware channel=%u result=%u", channel, result); }
        return result;
    }

    // ---- VCN2 复位：真正 power-cycle ----
    // 原生 AMDHWEngine::reset 在 VCN2 上提前返回（ring reset type 为 0xE 未初始化，*maskOut 留 0），
    // 于是 AMDHardware::resetHardware 不会去 reset 那条挂死的 HWChannel，时间戳永远不退休；
    // 而 AMDVCN2DecRing::reset() 是空桩，单靠环 vtable+0x130 也救不回来。
    // 参考 d0c9d74：把 *maskOut 填成 (1<<channelIndex) 让原生路径去 reset 通道，再自己做
    // releaseHardware → ring vtable+0x130 → initHardware 的整段上下电。
    // 回退：-NRedNoVCNEngineReset
    bool engineReset(void* self, UInt32 ringType, UInt32* resetMaskOut)
    {
        using Reset = bool (*)(void*, UInt32, UInt32*);
        // 只接管我们见过的 VCN2 引擎实例；其余引擎（GFX/compute/SDMA）走原生实现。
        if (self == nullptr || self != vcnEngine || ringType >= 3 || engineResetOriginal == 0) {
            return engineResetOriginal != 0 ? reinterpret_cast<Reset>(engineResetOriginal)(self, ringType, resetMaskOut)
                                            : false;
        }

        if (resetMaskOut != nullptr) { *resetMaskOut = 0; }

        void* hwChannel = getHwChannelAddr != 0
                            ? reinterpret_cast<void* (*)(void*, UInt32)>(getHwChannelAddr)(self, ringType)
                            : nullptr;
        if (hwChannel != nullptr) {
            const UInt32 channelIndex = *reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(hwChannel) + 0x0C);
            if (resetMaskOut != nullptr && channelIndex < 32) {
                *resetMaskOut = (1U << channelIndex);
            }
            else if (channelResetAddr != 0) {
                reinterpret_cast<void (*)(void*)>(channelResetAddr)(hwChannel);
            }
        }

        const UInt32 vcnChannel = kVCNDecChannel + ringType;
        if (releaseHardwareAddr != 0) {
            reinterpret_cast<bool (*)(void*, UInt32)>(releaseHardwareAddr)(self, vcnChannel);
        }

        void* const hwRing = *reinterpret_cast<void**>(static_cast<UInt8*>(self) + 0x50 + ringType * sizeof(void*));
        if (hwRing != nullptr) {
            void* const vtable = *reinterpret_cast<void**>(hwRing);
            if (vtable != nullptr) {
                auto* const ringInitHw = *reinterpret_cast<void (**)(void*)>(static_cast<UInt8*>(vtable) + 0x130);
                if (ringInitHw != nullptr) { ringInitHw(hwRing); }
            }
        }

        bool reinitOk = false;
        if (initHardwareOriginal != 0) {
            reinitOk = reinterpret_cast<bool (*)(void*, UInt32)>(initHardwareOriginal)(self, vcnChannel);
        }

        const auto count = __atomic_fetch_add(&engineResets, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32("NRedVCNEngineResets", count);
        SYSLOG("VCN", "engineReset: VCN2 power-cycle channel=%u ringType=%u reinit=%u count=%u", vcnChannel, ringType,
               reinitOk, count);
        return true;
    }


    // ---- VCN 复位风暴收敛 ----
    // 实测因果（docs/freeze-2026-12-01-sticky-wedge.md）：
    //   waitForHwStamp 超时 → 事件机判定 FenceNotRetired → FullAsicReset；
    //   复位后驱动不清理 pending 印章，下一次提交继续超时，于是形成 6~7 秒一次的复位风暴，
    //   直到解码会话被销毁才停。风暴期间 WindowServer 主线程阻塞在 Metal 提交流上。
    // 处置：同一 channel 连续 2 次超时后进入隔离，此后的印章等待直接返回成功，
    //       事件机不再判定 FenceNotRetired，把"整芯片复位"降级为"本帧丢帧"。
    // 隔离窗口 120s → 300s → 永久（到重启），避免反复试探又把整机拖死。
    // 回退：-NRedNoVCNStormGuard

    // 事件机层守卫：IOAccelEventMachine2::waitForStamp 是所有通道的实际等待点，
    // 超时后会 signalHardwareError → restart_channel → FullAsicReset。
    // 同一 (通道, 印章) 连续两次超时即说明栅栏已不可达，从此对该组合直接返回成功，
    // 不触发复位。按 (通道,印章) 组合自适应，不写死通道号。
    struct StampTrack
    {
        SInt32 ch{SInt32(-1)};
        UInt32 stamp{0};
        UInt32 count{0};
    };
    StampTrack stampTracks[8]{};

    SInt32 eventWaitStamp(void* self, SInt32 ch, UInt32 stamp, UInt32* gpuStamp)
    {
        using Wait    = SInt32 (*)(void*, SInt32, UInt32, UInt32*);
        auto original = reinterpret_cast<Wait>(eventStampOriginal);
        if (!original) { return 0; }

        const auto result = original(self, ch, stamp, gpuStamp);
        if (result == 0) {
            for (auto& t : stampTracks) {
                if (t.ch == ch && t.stamp == stamp) { t.count = 0; }
            }
            return result;
        }
        if (!stormGuard) { return result; }

        StampTrack* slot{nullptr};
        for (auto& t : stampTracks) {
            if (t.ch == ch && t.stamp == stamp) { slot = &t; break; }
        }
        if (!slot) {
            for (auto& t : stampTracks) {
                if (t.count == 0) { slot = &t; break; }
            }
            if (!slot) { slot = &stampTracks[0]; }
            slot->ch    = ch;
            slot->stamp = stamp;
            slot->count = 0;
        }
        if (++slot->count < 2) { return result; }

        const auto skipped = __atomic_fetch_add(&stormSkipped, 1U, __ATOMIC_RELAXED);
        if (skipped < 8) {
            SYSLOG("VCN", "storm guard: channel %d stamp %u fence unreachable, wait bypassed (%u)",
                   static_cast<int>(ch), stamp, skipped + 1);
        }
        NRed::singleton().setProp32("NRedVCNStormGuard", 1);
        __atomic_store_n(&stormEngages, skipped + 1, __ATOMIC_RELEASE);
        return 0;
    }

    UInt32 stormGuardWait(void* self, UInt32 stamp)
    {
        using Wait    = UInt32 (*)(void*, UInt32);
        auto original = reinterpret_cast<Wait>(waitStampOriginal);
        if (!stormGuard || !original) { return original ? original(self, stamp) : 0; }

        const auto now = mach_absolute_time();
        if (stormUntil != 0 && now < stormUntil) {
            if (__atomic_fetch_add(&stormSkipped, 1U, __ATOMIC_RELAXED) < 4) {
                SYSLOG("VCN", "storm guard: stamp %u wait skipped", stamp);
            }
            return 0;
        }
        if (stormUntil != 0) {
            stormUntil = 0;
            __atomic_store_n(&stampTimeouts, 0, __ATOMIC_RELEASE);
        }

        const auto result = original(self, stamp);
        if (result == 0) {
            __atomic_store_n(&stampTimeouts, 0, __ATOMIC_RELEASE);
            return result;
        }
        if (__atomic_fetch_add(&stampTimeouts, 1U, __ATOMIC_ACQ_REL) + 1 < 2) { return result; }

        const auto engage = __atomic_fetch_add(&stormEngages, 1U, __ATOMIC_ACQ_REL) + 1;
        UInt64     window = engage == 1 ? 120ULL : engage == 2 ? 300ULL : 0ULL;
        if (window) {
            UInt64 span{0};
            nanoseconds_to_absolutetime(window * 1000000000ULL, &span);
            stormUntil = now + span;
        }
        else {
            stormUntil = ~0ULL;
        }
        __atomic_store_n(&stampTimeouts, 0, __ATOMIC_RELEASE);
        NRed::singleton().setProp32("NRedVCNStormGuard", 1);
        NRed::singleton().setProp32("NRedVCNStormEngages", engage);
        SYSLOG("VCN", "storm guard engaged #%u (window=%llus) last ret=0x%X", engage, window, result);
        return result;
    }

    // ---- VCN 提交路径：回收被跳过的 replay CB ----
    // 参考 weachy/vithalchowdary d0c9d74（Renoir 同 GPU 已验证）：
    //   AMDVCN2DecChannel 提交时若 CB 带 flags & 0x02（skip guilty CB），原生实现直接返回，
    //   既不写栅栏包也不敲 doorbell，该 CB 的 HW 时间戳永远不回收。
    //   随后 waitForHwStamp 超时 → 事件机判 FenceNotRetired → restart_channel（只清 TS、不做
    //   power-cycle）→ WPTR 归零、环永久卡死 → 复位风暴。
    // 处置：在原函数返回后，按 AMDHWChannel 已验证偏移（+0x80 submitted / +0x84 completed /
    //   +0xC0 HW 时间戳指针）无锁地把时间戳推进到 submitted，使栅栏可回收。
    // 注意：不能在此调用 AMDHWChannel::reset()，AMDSWScheduler::advance() 已持有调度锁，
    //   reset() 会走 resetHwChannel() 在同一把锁上自死锁。
    // 回退：-NRedNoVCNSkipRetire
    mach_vm_address_t submitOriginal{0};
    UInt32            submitRetired{0};
    bool              skipRetire{true};

    UInt64 submitCommandBuffer(void* self, void* info)
    {
        using Submit  = UInt64 (*)(void*, void*);
        auto original = reinterpret_cast<Submit>(submitOriginal);
        // Sample the flags before the original runs: it consumes the descriptor and may clear it.
        const UInt32 flags  = info != nullptr ? *reinterpret_cast<const UInt32*>(info) : 0;
        const auto   result = original ? original(self, info) : 0;
        const auto   seen   = __atomic_fetch_add(&submitSeen, 1U, __ATOMIC_RELAXED) + 1;
        if ((seen & 0x3FU) == 0) { NRed::singleton().setProp32("NRedVCNSubmitSeen", seen); }
        if (!skipRetire || !self || !info) { return result; }
        if ((flags & 0x2U) == 0) { return result; }

        const UInt32 submitted = *reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(self) + 0x80);
        auto* const  completed = reinterpret_cast<volatile UInt32*>(static_cast<UInt8*>(self) + 0x84);
        auto* const  stamp     = *reinterpret_cast<volatile UInt32* const*>(static_cast<UInt8*>(self) + 0xC0);
        if (stamp != nullptr && stamp != completed) { __atomic_store_n(stamp, submitted, __ATOMIC_RELEASE); }
        __atomic_store_n(completed, submitted, __ATOMIC_RELEASE);

        const auto count = __atomic_fetch_add(&submitRetired, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32("NRedVCNSkipReplayRetired", count);
        if (count <= 8) {
            SYSLOG("VCN", "retired skipped replay CB (flags=0x%X ts=0x%X count=%u)", flags, submitted, count);
        }
        return result;
    }

    bool install(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size)
    {
        if (size < 6 || slide > ~mach_vm_address_t{0} - size) { return false; }
        size_t      patchCount{0};
        const auto* patches = VCNKernelProfiles::patches(currentKernelVersion().major(), patchCount);
        if (!patches || patchCount == 0 || patchCount > 32) { return false; }
        mach_vm_address_t addresses[32]{};
        mach_vm_address_t signal{0};
        if (!resolve(patcher, id, "__ZN26AMDRadeonX6000_AMDHardware22signalGPUWorkSubmittedEv", signal, slide, size)) {
            return false;
        }
        for (size_t i = 0; i < patchCount; ++i) {
            const auto&       patch = patches[i];
            mach_vm_address_t function{0};
            if (!resolve(patcher, id, patch.symbol, function, slide, size)) { return false; }
            addresses[i] = function + patch.offset;
            if (patch.newSlot == 0) {
                const auto next = addresses[i] + 5;
                if (next < addresses[i]
                    || (signal >= next ? signal - next > 0x7FFFFFFFULL : next - signal > 0x80000000ULL))
                {
                    return false;
                }
            }
            if (function > ~mach_vm_address_t{0} - patch.offset || addresses[i] < slide
                || addresses[i] > slide + size - sizeof(patch.original)
                || memcmp(reinterpret_cast<void*>(addresses[i]), patch.original, sizeof(patch.original)))
            {
                SYSLOG("VCN", "kernel code mismatch: %s+0x%X", patch.symbol, patch.offset);
                return false;
            }
        }
        if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) { return false; }
        for (size_t i = 0; i < patchCount; ++i) {
            const auto& patch = patches[i];
            UInt8       replacement[6];
            memcpy(replacement, patch.original, sizeof(replacement));
            if (patch.newSlot) { memcpy(replacement + 2, &patch.newSlot, sizeof(patch.newSlot)); }
            else {
                const auto displacement = static_cast<SInt32>(signal - addresses[i] - 5);
                replacement[0]          = 0xE8;
                memcpy(replacement + 1, &displacement, sizeof(displacement));
                replacement[5] = 0x90;
            }
            memcpy(reinterpret_cast<void*>(addresses[i]), replacement, sizeof(replacement));
        }
        MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
        // 基础路由：任一失败则回滚本函数已打上的代码补丁。
        KernelPatcher::RouteRequest base[] = {
            {"__ZN26AMDRadeonX6000_AMDHardware22signalGPUWorkSubmittedEv", signalWork, signalOriginal},
            {"__ZN39AMDRadeonX6000_AMDAccelSharedUserClient5startEP9IOService", clientStart, clientStart6000},
            {"__ZN39AMDRadeonX6000_AMDAccelSharedUserClient4stopEP9IOService", clientStop, clientStop6000},
            {"__ZN29AMDRadeonX6000_AMDAccelShared11SurfaceCopyEPjyP12IOAccelEvent", surfaceCopy, copy6000},
            {"__ZN30AMDRadeonX6000_AMDVCN2HWEngine12initHardwareE21eAMDAccelVideoChannel", initHardware,
             initHardwareOriginal},
        };
        if (!patcher.routeMultiple(id, base, arrsize(base), slide, size)) {
            patcher.clearError();
            if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) == KERN_SUCCESS) {
                for (size_t i = 0; i < patchCount; ++i) {
                    memcpy(reinterpret_cast<void*>(addresses[i]), patches[i].original, 6);
                }
                MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
            }
            return false;
        }

        // 可选路由：缺失时只关闭对应子功能，不让既有补丁整体失败。
        // 1) 印章等待：风暴守卫的肖位点。
        bool haveStamp =
            resolve(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel14waitForHwStampEj", waitStampOriginal, slide,
                    size);
        if (haveStamp) {
            KernelPatcher::RouteRequest route{"__ZN27AMDRadeonX6000_AMDHWChannel14waitForHwStampEj", stormGuardWait,
                                              waitStampOriginal};
            haveStamp = patcher.routeMultiple(id, &route, 1, slide, size);
            patcher.clearError();
        }
        if (!haveStamp) { NRed::singleton().setProp32("NRedVCNStormGuardMissing", 1); }

        // 2) 提交路径：回收被跳过的 replay CB，治"WPTR 归零 + 印章永不回收"的死环。
        bool haveSubmit = skipRetire;
        if (haveSubmit) {
            haveSubmit = resolve(patcher, id,
                                 "__ZN27AMDRadeonX6000_AMDHWChannel19submitCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
                                 submitOriginal, slide, size);
        }
        if (haveSubmit) {
            KernelPatcher::RouteRequest route{
                "__ZN27AMDRadeonX6000_AMDHWChannel19submitCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
                submitCommandBuffer, submitOriginal};
            haveSubmit = patcher.routeMultiple(id, &route, 1, slide, size);
            patcher.clearError();
        }
        NRed::singleton().setProp32("NRedVCNSkipRetire", haveSubmit);
        if (!haveSubmit) { SYSLOG("VCN", "skip-replay retire hook unavailable"); }

        // 3) 复位路径：VCN2 真正上下电。原生 reset 在 VCN2 上留 mask=0 直接返回，
        //    挂死的环永远不会被 reset，于是只能靠整卡复位，形成 6~7 秒一轮的风暴。
        bool haveReset = !checkKernelArgument("-NRedNoVCNEngineReset");
        if (haveReset) {
            haveReset = resolve(patcher, id, "__ZN26AMDRadeonX6000_AMDHWEngine5resetE18_eAMD_HW_RING_TYPEPj",
                                engineResetOriginal, slide, size);
        }
        if (haveReset) {
            resolve(patcher, id, "__ZN30AMDRadeonX6000_AMDVCN2HWEngine15releaseHardwareE21eAMDAccelVideoChannel",
                    releaseHardwareAddr, slide, size);
            resolve(patcher, id, "__ZN26AMDRadeonX6000_AMDHWEngine12getHWChannelE18_eAMD_HW_RING_TYPE",
                    getHwChannelAddr, slide, size);
            resolve(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel5resetEv", channelResetAddr, slide, size);
            KernelPatcher::RouteRequest route{"__ZN26AMDRadeonX6000_AMDHWEngine5resetE18_eAMD_HW_RING_TYPEPj",
                                              engineReset, engineResetOriginal};
            haveReset = patcher.routeMultiple(id, &route, 1, slide, size);
            patcher.clearError();
        }
        engineResetHook = haveReset;
        NRed::singleton().setProp32("NRedVCNEngineResetHook", haveReset ? 1 : 0);
        if (!haveReset) { SYSLOG("VCN", "engine reset power-cycle hook unavailable"); }
        return true;
    }

}    // namespace

void VCN::init()
{
    // -NRedNoVCNEngine：仅关闭本地 VCN 引擎分配（保留用户态补丁），用于在旧系统上二分定位挂死来源。
    requested = checkKernelArgument("-NRedVideoFix") && !checkKernelArgument("-NRedNoVCNEngine");
    // -NRedNoVCNStormGuard：关闭印章超时收敛（风暴会照旧每 6~7 秒一次全芯片复位）。
    stormGuard = !checkKernelArgument("-NRedNoVCNStormGuard");
    // -NRedNoVCNSkipRetire：关闭"回收被跳过 replay CB"的提交钩子，用于二分定位。
    skipRetire = !checkKernelArgument("-NRedNoVCNSkipRetire");
    if (checkKernelArgument("-NRedVideoFix") && !requested) { NRed::singleton().setProp32("NRedVCNEngineDisabled", 1); }
    if (requested) {
        lilu.onKextLoadForce(&x6000);
        lilu.onKextLoadForce(&accelFam);
    }
}
bool VCN::ready()
{
    return supported() && __atomic_load_n(&loadCompleted, __ATOMIC_ACQUIRE) && has5000 && has6000 && hooks;
}
bool  VCN::allocated() { return ready() && engineAllocated; }
void* VCN::allocateEngine()
{
    if (!ready()) {
        NRed::singleton().setProp32("NRedVCNAllocationSkipped", requested);
        return nullptr;
    }
    auto* engine    = engineClass->alloc();
    engineAllocated = engine != nullptr;
    if (!engineAllocated) { __atomic_store_n(&loadCompleted, false, __ATOMIC_RELEASE); }
    NRed::singleton().setProp32("NRedVCNEngineAllocated", engineAllocated);
    return engine;
}

void VCN::processKext(KernelPatcher& patcher, size_t id, mach_vm_address_t slide, size_t size)
{
    if (!supported()) { return; }

    if (id == accelFam.loadIndex) {
        if (resolve(patcher, id, "__ZN19IOAccelEventMachine213waitForStampEijPj", eventStampOriginal, slide,
                    size)) {
            KernelPatcher::RouteRequest route{"__ZN19IOAccelEventMachine213waitForStampEijPj", eventWaitStamp,
                                              eventStampOriginal};
            eventStampHooked = patcher.routeMultiple(id, &route, 1, slide, size);
            patcher.clearError();
        }
        NRed::singleton().setProp32("NRedVCNEventStampHooked", eventStampHooked);
        SYSLOG("VCN", "event machine stamp hook=%u", eventStampHooked);
        return;
    }

    const auto old = id == kextRadeonX5000.loadIndex;
    if (!old && id != x6000.loadIndex) { return; }
    if (!verifyKernelABI(patcher, id, slide, size, old)) {
        if (old) { has5000 = false; }
        else {
            has6000 = hooks = false;
        }
        __atomic_store_n(&loadCompleted, false, __ATOMIC_RELEASE);
        NRed::singleton().setProp32("NRedVCNKernelABIRejected", 1);
        NRed::singleton().setProp32(old ? "NRedVCNX5000Prepared" : "NRedVCNX6000Prepared", 0);
        SYSLOG("VCN", "%s ABI mismatch; bridge disabled", old ? "X5000" : "X6000");
        return;
    }
    NRed::singleton().setProp32(old ? "NRedVCNX5000ABIValidated" : "NRedVCNX6000ABIValidated", 1);
    bool ok = true;
    for (size_t i = 0; i < arrsize(classes); ++i) {
        char name[112];
        snprintf(name, sizeof(name), "__ZN%uAMDRadeonX%s_%s10gMetaClassE", lengths[i], old ? "5000" : "6000",
                 classes[i]);
        auto& target  = old ? pairs[i].oldClass : pairs[i].newClass;
        ok           &= resolve(patcher, id, name, target, slide, size);
    }
    if (old) {
        // 14.x 的 VCN 通道走 X5000 自己的信道实现；先探明哪些符号存在，供后续按真实名字挂钩。
        static constexpr const char* probes[] = {
            "__ZN27AMDRadeonX5000_AMDHWChannel14waitForHwStampEj",
            "__ZN27AMDRadeonX5000_AMDHWChannel11waitForIdleEj",
            "__ZN27AMDRadeonX5000_AMDHWChannel16timestampUpdatedEv",
            "__ZN27AMDRadeonX5000_AMDHWChannel5resetEv",
            "__ZN28AMDRadeonX5000_IAMDHWChannel14waitForHwStampEj",
            "__ZN30AMDRadeonX5000_AMDVCN2HWEngine12initHardwareE21eAMDAccelVideoChannel",
            "__ZN30AMDRadeonX5000_AMDVCN2HWEngine6isIdleEv",
            "__ZN26AMDRadeonX5000_AMDHardware22signalGPUWorkSubmittedEv",
            "__ZN41AMDRadeonX5000_AMDAccelChannel14waitForHwStampEj",
            "__ZN41AMDRadeonX5000_AMDAccelChannel11waitForIdleEj",
        };
        UInt32 probeMask{0};
        for (size_t i = 0; i < arrsize(probes); ++i) {
            mach_vm_address_t addr{0};
            addr = patcher.solveSymbol(id, probes[i], slide, size, true);
            if (addr) {
                probeMask |= (1U << i);
                SYSLOG("VCN", "probe found: %s", probes[i]);
            }
            patcher.clearError();
        }
        NRed::singleton().setProp32("NRedVCNProbeMask", probeMask);
        ok &= resolve(patcher, id, "__ZN39AMDRadeonX5000_AMDAccelSharedUserClient5startEP9IOService", clientStart5000,
                      slide, size);
        ok &= resolve(patcher, id, "__ZN39AMDRadeonX5000_AMDAccelSharedUserClient4stopEP9IOService", clientStop5000,
                      slide, size);
        ok &= resolve(patcher, id, "__ZN29AMDRadeonX5000_AMDAccelShared11SurfaceCopyEPjyP12IOAccelEvent", copy5000,
                      slide, size);
        ok &=
            resolve(patcher, id, "__ZN30AMDRadeonX5000_AMDGFX9Hardware15notifyGfxAccessEv", notifyAccess, slide, size);
        KernelPatcher::RouteRequest routes[] = {
            {"__ZN37AMDRadeonX5000_AMDGraphicsAccelerator5startEP9IOService", acceleratorStart,
             acceleratorStartOriginal},
            {"__ZN37AMDRadeonX5000_AMDGraphicsAccelerator9newSharedEv", newShared, newSharedOriginal},
            {"__ZN37AMDRadeonX5000_AMDGraphicsAccelerator19newSharedUserClientEv", newClient, newClientOriginal},
            {"__ZN41AMDRadeonX5000_AMDGFX9GraphicsAccelerator15newVideoContextEv", newVideo, newVideoOriginal},
            {"__ZN31AMDRadeonX5000_IAMDSMLInterface18createSMLInterfaceEj", createSML, sml5000},
        };
        if (ok) {
            ok = patcher.routeMultiple(id, routes, arrsize(routes), slide, size);
            patcher.clearError();
        }
        has5000 = ok;
        if (ok) {
            KernelPatcher::RouteRequest route{"__ZN15OSMetaClassBase12safeMetaCastEPKS_PK11OSMetaClass", safeCast,
                                              safeCastOriginal};
            ok = patcher.routeMultipleLong(KernelPatcher::KernelID, &route, 1);
            patcher.clearError();
            has5000 = ok;
        }
    }
    else {
        ok &= resolve(patcher, id, "__ZN30AMDRadeonX6000_AMDVCN2HWEngine10gMetaClassE", engineClass, slide, size);
        ok &= resolve(patcher, id, "__ZN29AMDRadeonX6000_AMDAccelShared10gMetaClassE", sharedClass, slide, size);
        ok &= resolve(patcher, id, "__ZN39AMDRadeonX6000_AMDAccelSharedUserClient10gMetaClassE", clientClass, slide,
                      size);
        ok &= resolve(patcher, id, "__ZN42AMDRadeonX6000_AMDGFX10GraphicsAccelerator15newVideoContextEv", newVideo6000,
                      slide, size);
        ok &= resolve(patcher, id, "__ZN31AMDRadeonX6000_IAMDSMLInterface18createSMLInterfaceEj", sml6000, slide, size);
        if (ok) { ok = install(patcher, id, slide, size); }
        has6000 = hooks = ok;
        NRed::singleton().setProp32("NRedVCNIdleGfxOffFix", ok);
    }
    NRed::singleton().setProp32(old ? "NRedVCNX5000Prepared" : "NRedVCNX6000Prepared", ok);
    SYSLOG("VCN", "%s prepared=%u ready=%u", old ? "X5000" : "X6000", ok, ready());
}
