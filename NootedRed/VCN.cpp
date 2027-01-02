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
    // VCN0Dec 实际运行在 AMDRadeonX5000_AMDHWChannel 上：补齐 X5000 的等待/同步入口。
    mach_vm_address_t       waitX5000Original{0}, tsUpdateX5000{0}, checkHwStampX5000{0};
    mach_vm_address_t       tsUpdateX6000{0}, checkHwStampX6000{0};
    UInt32                  hwStampSyncs{0};
    // VCN 通道白名单：只有 VCN 引擎自己的 HWChannel 允许做印章重同步。
    // waitForHwStamp 是 GFX/compute/SDMA/VCN 共用的方法，无差别改写会把合成 compute
    // 的未完成 kernel 标记成完成，直接导致花屏（2026-12-14 07:42 computeUQ7 崩溃）。
    mach_vm_address_t       initHardwareX5000Original{0}, getHwChannelX5000{0};
    void*                   vcnChannels[8]{};
    // 与 vcnChannels 一一对应的硬件通道号（+0x0C），用于在共用提交钩子上认出 VCN 通道。
    UInt32                  vcnChannelIdx[8]{};
    UInt32                  vcnChannelCount{0};
    // VCN2 引擎实例集合：X5000 与 X6000 两套类名都可能参与 initHardware，
    // 只用单个槽会被后写覆盖，导致通道判据恒 false（修复静默失效）。
    void*                   vcnEngines[4]{};
    UInt32                  vcnEngineCount{0};
    // VCN2 复位 power-cycle 相关
    constexpr UInt32        kVCNDecChannel{8};    // eAMDAccelVideoChannel: 解码
    mach_vm_address_t       engineResetOriginal{0};
    mach_vm_address_t       releaseHardwareAddr{0};
    mach_vm_address_t       getHwChannelAddr{0};
    mach_vm_address_t       channelResetAddr{0};
    void*                   vcnEngine{nullptr};
    UInt32                  engineResets{0};
    UInt32                  submitSeen{0};
    // 经过提交钩子的硬件通道号位图（bit N = 通道号 N），用于确认 VCN0Dec 是否走这条共用钩子。
    UInt32                  submitIdxMask{0};
    bool                    engineResetHook{false};
    // 印章等待观测开关（默认开，只统计不改语义）：-NRedNoVCNStormGuard 关掉。
    bool                    stampObserver{true};
    UInt32                  stampTimeouts{0};
    // 印章补齐开关（默认关）：-NRedVCNRetireRescue 打开。与 -NRedVCNStallWatch 任一开启即启用
    // repairStamp（优先抄 +0xC0 硬件已完成值，硬件没前进时按 submitted 兜底，兜底落后量 ≤ kMaxRescueLag）。
    bool                    retireRescue{false};
    UInt32                  retireRescues{0};
    // 硬件印章领先驱动记账的次数（2027-01-02 的真因形态，单独计数便于回归确认）。
    UInt32                  hwStampAhead{0};
    // 提交侧卡死看门狗（-NRedVCNStallWatch）：2026-12-22 20:17 部署的"等待层救援"跑了 4 天一次都没触发
    // （NRedVCNStampTimeouts 恒为 0），而同期 VCN0Dec 被复位 25 次 —— 说明 waitForHwStamp 根本不超时，
    // 判 FenceNotRetired 并 restart_channel 的是上层事件机的 waitForStamp，救援挂错了层。
    // 这里改在提交路径上判定：completed 连续 kStallNanos 没有前进而 submitted 还在前面，就是完成写回丢了。
    bool                    stallWatch{false};
    UInt32                  stallWatchCalls{0};
    UInt32                  stallWatchRepairs{0};
    constexpr UInt64        kStallNanos{2000000000ULL};
    // 允许救援的最大落后量。2026-12-22 13:00 的 VCN0Dec 实测 Completed 0x09d7 / Submitted 0x09d9，
    // 落后 2；落后超过这个量说明不是丢完成写回，而是环真的没在跑，必须交回驱动复位。
    constexpr UInt32        kMaxRescueLag{8};
    // 硬件印章能领先驱动记账的量。2027-01-02 实测驱动 completed 停在 0x1077e，硬件 read 已到 0x10800，
    // 差 0x82；给到 0x1000 的余量足够覆盖正常积压，又能挡住字段语义漂移时抄进来的垃圾值。
    constexpr UInt32        kMaxHwAhead{0x1000};
    // 超时统计按通道各算一份，避免一条挂住的 VCN 通道把别的通道数据搅在一起。
    // [arrsize(vcnChannels)] 是未登记通道的兜底槽。
    struct StampSlot
    {
        void*  channel{nullptr};
        UInt32 timeouts{0};
        // 提交侧卡死看门狗用：completed 上次观测值与它最后一次前进的时刻。
        UInt32     lastCompleted{0};
        UInt64     lastAdvanceNs{0};
        UInt32     stalls{0};
    };
    StampSlot stampSlots[arrsize(vcnChannels) + 1]{};
    // ---- 复位发起链观测（只读；-NRedVCNResetProbe 打开）----
    // 2026-12-21 15:06 复盘：5 次 GPU Reset（间隔 20 秒，报告里 Application=VTDecoderXPCServ）
    // 期间 NRedVCNStampTimeouts 一次都没出现、NRedVCNSkipReplayRetired 也是 0。
    // 说明复位既不是从我们挂的 waitForHwStamp 超时发起，也不是被跳过的 replay CB。
    // 与其在错的门口继续伪造语义，这里先在 AMDHardware::resetHardware 上看住发起点，
    // 并在复位瞬间抓一次 VCN 通道的 submitted/completed/HW 印章，
    // 用来区分"印章落后于提交"（丢 EOP 写）还是"环根本没动"（硬件真挂）。
    mach_vm_address_t resetHwX5000Original{0}, resetHwX6000Original{0};
    UInt32            resetHwCount{0};
    bool              resetProbe{false};
    // 两套 kext 各自的加载偏移：复位调用点只记"kext 内偏移"，事后可以用 nm/反汇编
    // 直接对到函数，不需要在运行态猜 slide。
    mach_vm_address_t slideX5000{0}, slideX6000{0};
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
    void recordVcnChannel(void* channel)
    {
        if (!channel) { return; }
        const auto count = __atomic_load_n(&vcnChannelCount, __ATOMIC_ACQUIRE);
        for (UInt32 i = 0; i < count && i < arrsize(vcnChannels); ++i) {
            if (__atomic_load_n(&vcnChannels[i], __ATOMIC_ACQUIRE) == channel) { return; }
        }
        const auto slot = __atomic_fetch_add(&vcnChannelCount, 1U, __ATOMIC_ACQ_REL);
        if (slot >= arrsize(vcnChannels)) { return; }
        vcnChannels[slot] = channel;
        // 同时记下它的硬件通道号（AMDHWChannel +0x0C，26.7.3 已核）。提交路径上的通道对象未必带同一个
        // 引擎指针（AMDHWChannel::submitCommandBuffer 是 GFX/SDMA/VCN 共用的），按号匹配才可靠。
        vcnChannelIdx[slot] = *reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(channel) + 0x0C);
        NRed::singleton().setProp32("NRedVCNChannelIdx", vcnChannelIdx[slot]);
    }

    // 引擎/通道集合登记：X5000 与 X6000 两套类名都要记，避免后写覆盖。
    void recordVcnEngine(void* engine)
    {
        if (!engine) { return; }
        const auto count = __atomic_load_n(&vcnEngineCount, __ATOMIC_ACQUIRE);
        for (UInt32 i = 0; i < count && i < arrsize(vcnEngines); ++i) {
            if (vcnEngines[i] == engine) { return; }
        }
        const auto slot = __atomic_fetch_add(&vcnEngineCount, 1U, __ATOMIC_ACQ_REL);
        if (slot >= arrsize(vcnEngines)) { return; }
        vcnEngines[slot] = engine;
        if (vcnEngine == nullptr) { vcnEngine = engine; }   // engineReset 只用到引擎集合判定
        NRed::singleton().setProp32("NRedVCNEngineCount", vcnEngineCount);
    }

    bool isVcnEngine(void* engine)
    {
        if (engine == nullptr) { return false; }
        const auto count = __atomic_load_n(&vcnEngineCount, __ATOMIC_ACQUIRE);
        for (UInt32 i = 0; i < count && i < arrsize(vcnEngines); ++i) {
            if (vcnEngines[i] == engine) { return true; }
        }
        return false;
    }

    // 按"通道归属的引擎"识别 VCN：channel+0x20 是引擎指针。
    // 依据 26.7.3 AMDRadeonX5000_AMDHWChannel::timestampUpdated @0x436ad49：
    //   mov rdi, qword ptr [rbx + 0x20]   ← 通道的引擎
    bool isVcnEngineChannel(const void* self)
    {
        if (self == nullptr) { return false; }
        const auto engine = *reinterpret_cast<void* const*>(static_cast<const UInt8*>(self) + 0x20);
        return isVcnEngine(engine);
    }

    // 按硬件通道号认 VCN：提交钩子挂在 AMDHWChannel::submitCommandBuffer 上，GFX/SDMA/compute/VCN
    // 全都从这儿过，而它们带出来的 +0x20 引擎指针并不总是与 initHardware 登记的是同一个对象。
    // 通道号（+0x0C）是硬件固定值，登记时逐通道记下来再比对，既不写死也能稳定命中。
    bool isVcnChannelByIndex(const void* self)
    {
        if (self == nullptr) { return false; }
        const auto idx   = *reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(self) + 0x0C);
        const auto count = __atomic_load_n(&vcnChannelCount, __ATOMIC_ACQUIRE);
        for (UInt32 i = 0; i < count && i < arrsize(vcnChannelIdx); ++i) {
            if (vcnChannelIdx[i] == idx) { return true; }
        }
        return false;
    }

    bool isVcnChannel(const void* self) { return isVcnEngineChannel(self) || isVcnChannelByIndex(self); }

    // 硬件完成印章：+0xC0 指向硬件写回的完成值（timestampUpdated @0x436ad7c 正是读它
    // 得到 completed），+0x80 是 submitted。两者本身只读；能写的只有驱动自己的记账 +0x84，
    // 且只在原生等待已失败、请求的印章确实卡住时，把 +0xC0 已经写下的硬件值补进 +0x84
    // （见 repairStamp）——不伪造完成，只同步硬件真值。

    bool initHardware(void* self, UInt32 channel)
    {
        const auto result = reinterpret_cast<bool (*)(void*, UInt32)>(initHardwareOriginal)(self, channel);
        // 记下 VCN2 引擎实例：engineReset 只对这些对象做 power-cycle，其它引擎（GFX/SDMA）原样放行。
        recordVcnEngine(self);
        // 引擎自己的解码/编码通道登记进白名单，后续印章重同步只作用在这几个对象上。
        if (self != nullptr && getHwChannelAddr != 0) {
            auto get = reinterpret_cast<void* (*)(void*, UInt32)>(getHwChannelAddr);
            for (UInt32 rt = 0; rt < 3; ++rt) { recordVcnChannel(get(self, rt)); }
            NRed::singleton().setProp32("NRedVCNChannels", vcnChannelCount);
        }
        NRed::singleton().setProp32("NRedVCNGetChannelAddr", getHwChannelAddr != 0 ? 1 : 0);
        NRed::singleton().setProp32("NRedVCNLastHardwareInit", result);
        auto count = __atomic_fetch_add(&hardwareInitCount, 1U, __ATOMIC_RELAXED);
        if (count < 16) { SYSLOG("VCN", "initHardware channel=%u result=%u", channel, result); }
        return result;
    }

    bool initHardwareX5000(void* self, UInt32 channel)
    {
        const auto result = reinterpret_cast<bool (*)(void*, UInt32)>(initHardwareX5000Original)(self, channel);
        // X5000 这条路径同样要登记引擎，否则 isVcnEngineChannel 永远匹配不到（修复会静默失效）。
        recordVcnEngine(self);
        if (self != nullptr && getHwChannelX5000 != 0) {
            auto get = reinterpret_cast<void* (*)(void*, UInt32)>(getHwChannelX5000);
            for (UInt32 rt = 0; rt < 3; ++rt) { recordVcnChannel(get(self, rt)); }
            NRed::singleton().setProp32("NRedVCNX5000Channels", vcnChannelCount);
            SYSLOG("VCN", "X5000 VCN channels registered=%u", vcnChannelCount);
        }
        NRed::singleton().setProp32("NRedVCNX5000GetChannelAddr", getHwChannelX5000 != 0 ? 1 : 0);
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
        if (self == nullptr || !isVcnEngine(self) || ringType >= 3 || engineResetOriginal == 0) {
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


    // ---- 印章等待：只观测，不改语义 ----
    // 2026-12-21 登录卡死复盘：waitForHwStamp 超时本身不是复位的起点，判 FenceNotRetired 的是上层
    // IOAccelEventMachine2::waitForStamp（它自己会等满 5 秒）。所以在这层伪造"成功"毫无收敛作用：
    //   · 重同步成功后 return 1 —— 事件机侧的印章依然没回收，照样 restart_channel VCN0Dec；
    //   · 隔离期内直接放行 —— 硬件连工作都没收到，印章永远不前进，于是每 20 秒一轮复位风暴
    //     （2026-12-21 00:53 的 6 份 gpuRestart 就是这个形状）。
    // 两次登录事故（computeUQ7 每 12 秒复位、VCN0Dec 每 20 秒复位）本质是同一类"对调用方说谎"。
    // 因此这里只做两件事：统计超时、限流打日志；返回值一律原样交回原生实现，复位语义由驱动自己判。

    StampSlot& stampSlotFor(const void* channel)
    {
        const auto count = __atomic_load_n(&vcnChannelCount, __ATOMIC_ACQUIRE);
        for (UInt32 i = 0; i < count && i < arrsize(vcnChannels); ++i) {
            if (vcnChannels[i] == channel) { return stampSlots[i]; }
        }
        return stampSlots[arrsize(vcnChannels)];
    }

    void noteStampTimeout(const char* who, void* self, UInt32 stamp)
    {
        const auto total = __atomic_fetch_add(&stampTimeouts, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32("NRedVCNStampTimeouts", total);
        auto&      slot  = stampSlotFor(self);
        slot.channel     = self;
        const auto mine  = __atomic_fetch_add(&slot.timeouts, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32("NRedVCNStampTimeoutsChannel", mine);
        if (total <= 8 || (total & 0x3FU) == 0) {
            SYSLOG("VCN", "%s waitForHwStamp timeout: stamp 0x%X channel %p total %u this channel %u", who, stamp,
                   self, total, mine);
        }
    }

    // ---- 印章补齐（-NRedVCNRetireRescue / -NRedVCNStallWatch 任一开启即生效）----
    // 2026-12-22 13:00:57 的复位报告由驱动自己 dump 了全部通道时间戳，只有解码通道落后：
    //   [12] VCN0Dec  CompletedTS 0x000009d7  SubmittedTS 0x000009d9   （差 2）
    //   其余 20 个通道（GFX/SDMA0/computeUQ0-7/VCN0Enc/VCN0EncLLQ/VMPT）Completed==Submitted。
    // 一个解码 CB 是毫秒级的活，原生等满超时后仍差 2，只能是最后两个 CB 的完成写回丢了，
    // 通道不会自己退休，上层事件机随即判 FenceNotRetired 并 restart_channel。
    // 与 2026-12-21 00:53 那次风暴的区别：那两次是"只改返回值"（重同步 return 1 / 隔离窗口放行），
    // 通道与硬件印章一动不动，事件机侧照样等不到，于是每 20 秒一轮复位。这里只写驱动自己的
    // 记账（+0x84），且优先抄 +0xC0 指向的硬件已完成值；硬件印章本身只读，绝不代它宣布完成。
    // 判据只用通道状态，不看函数返回值：2027-01-02 的现场证明原生 waitForHwStamp 失败时返回的是
    // IOReturn 错误码（ret 0xe00002e9），而此前这里按"非 0 = 成功"处理，于是每次真卡死都被第一行
    // 直接放行，超时计数与救援一次都没跑过（NRedVCNStampTimeouts / RetireRescues 恒不存在）。
    // 现在改成问"请求的印章到底退了没有"，与返回值语义无关。
    bool stampStalled(void* self, UInt32 stamp)
    {
        if (self == nullptr || !isVcnChannel(self)) { return false; }
        const UInt32 completed =
            __atomic_load_n(reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(self) + 0x84), __ATOMIC_ACQUIRE);
        return static_cast<SInt32>(stamp - completed) > 0;
    }

    // 把驱动缓存的完成值（+0x84）补到硬件已经写回的位置。
    // 首选硬件印章（+0xC0 指向硬件写回的完成值）：它不是"我们宣布完成"，而是硬件自己已经写下的
    // 真值，只是驱动记账没同步过来 —— 2027-01-02 现场即 completed 0x1077e / 硬件 read 0x10800 /
    // 请求的 0x10780 早已被硬件越过，仍然每 2 秒报 not expired 并 restart_channel。
    // 兜底仍是旧的 submitted 补齐（仅当硬件印章也没前进时），保留已验证过的极端形态。
    // +0xC0 指向的是硬件拥有的写回位，这里只读，绝不回写。
    bool repairStamp(void* self, UInt32 stamp)
    {
        if (!(stallWatch || retireRescue) || self == nullptr || !isVcnChannel(self)) { return false; }
        auto* const  base      = static_cast<UInt8*>(self);
        const UInt32 submitted = __atomic_load_n(reinterpret_cast<const UInt32*>(base + 0x80), __ATOMIC_ACQUIRE);
        const UInt32 completed = __atomic_load_n(reinterpret_cast<const UInt32*>(base + 0x84), __ATOMIC_ACQUIRE);

        UInt32 target = completed;
        UInt32 hw     = 0xFFFFFFFFU;
        bool   fromHw = false;
        auto* const stampPtr = *reinterpret_cast<volatile UInt32* const*>(base + 0xC0);
        if (stampPtr != nullptr && reinterpret_cast<UInt64>(stampPtr) >= 0xFFFFFF8000000000ULL) {
            hw                = __atomic_load_n(stampPtr, __ATOMIC_ACQUIRE);
            const UInt32 gap  = hw - completed;
            if (static_cast<SInt32>(gap) > 0 && gap <= kMaxHwAhead) {
                target = hw;
                fromHw = true;
            }
        }
        if (!fromHw) {
            const UInt32 lag = submitted - completed;
            if (lag == 0 || lag > kMaxRescueLag) { return false; }
            target = submitted;
        }
        if (target == completed) { return false; }

        __atomic_store_n(reinterpret_cast<volatile UInt32*>(base + 0x84), target, __ATOMIC_RELEASE);
        const auto count = __atomic_fetch_add(&retireRescues, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32("NRedVCNRetireRescues", count);
        NRed::singleton().setProp32("NRedVCNRepairStamp", target);
        if (fromHw) {
            const auto hwCount = __atomic_fetch_add(&hwStampAhead, 1U, __ATOMIC_RELAXED) + 1;
            NRed::singleton().setProp32("NRedVCNHwStampAhead", hwCount);
        }
        if (count <= 8 || (count & 0x3FU) == 0) {
            // stamp 为 0 表示调用方是提交侧看门狗，没有等待中的印章；hw 未读到有效值时 hwValid=0。
            SYSLOG("VCN", "stamp repair(%s): completed 0x%X -> 0x%X hwValid %u hw 0x%X submitted 0x%X req 0x%X count %u",
                   stamp != 0 ? "wait" : "submit", completed, target, fromHw ? 1 : 0, hw, submitted, stamp, count);
        }
        return true;
    }

    // ---- 提交侧卡死看门狗（-NRedVCNStallWatch，默认关）----
    // 事实链：2026-12-22 20:17 换上"等待层救援"后连续运行 4 天，期间 VCN0Dec 被复位 25 次
    // （12-22 20:07 一波 25 次、12-26 13:37 起又涨到 25），但 NRedVCNStampTimeouts 与
    // NRedVCNRetireRescues 一次都没出现 —— 那条救援因返回值语义取反而从未执行。
    // 2027-01-02 又补上后半段：楔死时应用阻塞在 fence 上不再提交，本看门狗被饿死
    // （NRedVCNStallWatchCalls 定在 69632 不动），所以主判据已移到 waitForHwStamp 内部
    // （见 waitX5000Repair / stormGuardWait）。这里保留为提交侧的兜底，与等待侧共用 repairStamp。
    void stallWatchdog(void* self)
    {
        if (!stallWatch || self == nullptr || !isVcnChannel(self)) { return; }
        // 进入判定的次数单独计数（含 VCN 判定命中的通道），第一次就写属性，便于重启后立刻确认路径是否命中。
        const auto calls = __atomic_fetch_add(&stallWatchCalls, 1U, __ATOMIC_RELAXED) + 1;
        if (calls <= 1 || (calls & 0x1FFU) == 0) { NRed::singleton().setProp32("NRedVCNStallWatchCalls", calls); }

        auto* const  base      = static_cast<UInt8*>(self);
        const UInt32 submitted = __atomic_load_n(reinterpret_cast<const UInt32*>(base + 0x80), __ATOMIC_ACQUIRE);
        const UInt32 completed = __atomic_load_n(reinterpret_cast<const UInt32*>(base + 0x84), __ATOMIC_ACQUIRE);
        auto&        slot      = stampSlotFor(self);
        slot.channel           = self;

        AbsoluteTime now{0};
        UInt64       nowNs{0};
        clock_get_uptime(&now);
        absolutetime_to_nanoseconds(now, &nowNs);

        if (completed != slot.lastCompleted) {
            slot.lastCompleted = completed;
            slot.lastAdvanceNs = nowNs;
            return;
        }
        if (submitted == completed) { slot.lastAdvanceNs = nowNs; return; }
        if (slot.lastAdvanceNs == 0) { slot.lastAdvanceNs = nowNs; return; }
        if (nowNs - slot.lastAdvanceNs < kStallNanos) { return; }

        // 到这里即"completed 连续 kStallNanos 没前进、submitted 还在前面"，交给统一的补齐逻辑：
        // 优先抄硬件印章，硬件也没前进时按 submitted 兜底。
        if (!repairStamp(self, 0)) { return; }
        slot.lastCompleted = __atomic_load_n(reinterpret_cast<const UInt32*>(base + 0x84), __ATOMIC_ACQUIRE);
        slot.lastAdvanceNs = nowNs;
        const auto stalled = __atomic_fetch_add(&slot.stalls, 1U, __ATOMIC_RELAXED) + 1;
        const auto total   = __atomic_fetch_add(&stallWatchRepairs, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32("NRedVCNStallWatchRepairs", total);
        if (total <= 8 || (total & 0x3FU) == 0) {
            SYSLOG("VCN", "stall watchdog: completed 0x%X -> 0x%X (lag %u) repairs %u this channel %u", completed,
                   slot.lastCompleted, slot.lastCompleted - completed, total, stalled);
        }
    }

    UInt32 waitX5000Repair(void* self, UInt32 stamp)
    {
        using Wait    = UInt32 (*)(void*, UInt32);
        auto original = reinterpret_cast<Wait>(waitX5000Original);
        // 拿不到原生入口时保持历史行为（按成功放行），此时没有任何判据可用。
        if (!original) { return 1; }
        const auto result = original(self, stamp);
        // 判据看状态不看返回值：原生失败返回 IOReturn 错误码而非 0，按返回值判断会永远放行。
        if (!stampStalled(self, stamp)) { return result; }
        if (stampObserver) { noteStampTimeout("X5000", self, stamp); }
        // 补齐成功就再问原生一次，拿它自己的成功返回值；补齐没用就原样交回错误码，
        // 让驱动按老路复位通道（此时说明是环真挂了，不该由我们隐瞒）。
        if (repairStamp(self, stamp) && !stampStalled(self, stamp)) { return original(self, stamp); }
        return result;
    }

    UInt32 stormGuardWait(void* self, UInt32 stamp)
    {
        using Wait    = UInt32 (*)(void*, UInt32);
        auto original = reinterpret_cast<Wait>(waitStampOriginal);
        if (!original) { return 0; }
        const auto result = original(self, stamp);
        // 只处理 VCN2 引擎自己的通道；GFX/compute/SDMA 的超时与这里无关，不碰。
        if (!stampStalled(self, stamp)) { return result; }
        if (stampObserver) { noteStampTimeout("X6000", self, stamp); }
        if (repairStamp(self, stamp) && !stampStalled(self, stamp)) { return original(self, stamp); }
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
    mach_vm_address_t submitOriginal{0}, submitX5000Original{0};
    UInt32            submitRetired{0}, submitDropped{0};
    bool              skipRetire{false};

    // 判据改成"提交指针有没有推进"：CB 被丢弃时 +0x80 一动不动，
    // 这比只看 flags 位可靠——位组合的含义会随版本漂移，指针不前进是硬事实。
    UInt64 handleSubmit(const char* who, const char* dropProp, void* self, void* info,
                        UInt64 (*original)(void*, void*))
    {
        const UInt32 flags = info != nullptr ? *reinterpret_cast<const UInt32*>(info) : 0;
        UInt32       before = 0;
        // 钩子是全通道共用的：把经过的硬件通道号记成位图，重启后一眼看出 VCN0Dec(12) 到底走不走这里。
        if (self != nullptr) {
            const auto idx = *reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(self) + 0x0C);
            if (idx < 32 && (__atomic_load_n(&submitIdxMask, __ATOMIC_RELAXED) & (1U << idx)) == 0) {
                const auto mask = __atomic_fetch_or(&submitIdxMask, 1U << idx, __ATOMIC_RELAXED) | (1U << idx);
                NRed::singleton().setProp32("NRedVCNSubmitIdxMask", mask);
            }
        }
        // 提交前先看一眼通道有没有卡住：卡住时先补印章，再让这次提交照常下发。
        stallWatchdog(self);
        if (self != nullptr) { before = *reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(self) + 0x80); }
        const auto result = original != nullptr ? original(self, info) : 0;
        const auto after =
            self != nullptr ? *reinterpret_cast<const UInt32*>(static_cast<const UInt8*>(self) + 0x80) : 0;
        const auto seen = __atomic_fetch_add(&submitSeen, 1U, __ATOMIC_RELAXED) + 1;
        if ((seen & 0x3FU) == 0) { NRed::singleton().setProp32("NRedVCNSubmitSeen", seen); }
        if (!skipRetire || self == nullptr || info == nullptr) { return result; }
        if (after != before) { return result; }
        if ((flags & 0x200U) == 0) { return result; }
        if (!isVcnChannel(self)) { return result; }

        // 丢弃已确认：+0x80 未推进且带跳过位。把时间戳推进到 submitted，让栅栏可回收。
        // 注意：这里的策略与 repairStamp 相反——那个 CB 硬件根本没执行，没有"硬件真值"可抄，
        // 所以只能把硬件印章与驱动记账一起推到 submitted；而且必须同时写 +0xC0，否则原生后续
        // timestampUpdated 读到落后的硬件值会把 +0x84 拨回去，栅栏重新卡住。两处策略不同是有意的。
        auto* const completed = reinterpret_cast<volatile UInt32*>(static_cast<UInt8*>(self) + 0x84);
        auto* const stamp     = *reinterpret_cast<volatile UInt32* const*>(static_cast<UInt8*>(self) + 0xC0);
        const auto  submitted = before;
        if (stamp != nullptr && stamp != completed) { __atomic_store_n(stamp, submitted, __ATOMIC_RELEASE); }
        __atomic_store_n(completed, submitted, __ATOMIC_RELEASE);

        const auto dropped = __atomic_fetch_add(&submitDropped, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32(dropProp, dropped);
        const auto count = __atomic_fetch_add(&submitRetired, 1U, __ATOMIC_RELAXED) + 1;
        NRed::singleton().setProp32("NRedVCNSkipReplayRetired", count);
        if (count <= 8) {
            SYSLOG("VCN", "%s retired dropped CB (flags=0x%X ts=0x%X retired=%u dropped=%u)", who, flags, submitted,
                   count, dropped);
        }
        return result;
    }

    UInt64 submitCommandBuffer(void* self, void* info)
    {
        using Submit  = UInt64 (*)(void*, void*);
        auto  original = reinterpret_cast<Submit>(submitOriginal);
        return handleSubmit("X6000", "NRedVCNSubmitDroppedX6000", self, info, original);
    }

    // VCN0Dec 走的是 X5000 的通道实现：不挂这里，解码 CB 的丢弃永远看不到。
    UInt64 submitCommandBufferX5000(void* self, void* info)
    {
        using Submit  = UInt64 (*)(void*, void*);
        auto  original = reinterpret_cast<Submit>(submitX5000Original);
        return handleSubmit("X5000", "NRedVCNSubmitDroppedX5000", self, info, original);
    }

    // ---- 复位发起链：只观测 ----
    // AMDHWChannel 偏移（26.7.3 已核）：+0x0C channel index、+0x80 submitted、
    // +0x84 completed、+0xC0 指向硬件写回的完成印章。全部只读。
    void dumpVcnChannelState(const char* who)
    {
        const auto count = __atomic_load_n(&vcnChannelCount, __ATOMIC_ACQUIRE);
        for (UInt32 i = 0; i < count && i < arrsize(vcnChannels); ++i) {
            auto* const c = static_cast<UInt8*>(vcnChannels[i]);
            if (c == nullptr) { continue; }
            const UInt32 index     = *reinterpret_cast<const UInt32*>(c + 0x0C);
            const UInt32 submitted = *reinterpret_cast<const UInt32*>(c + 0x80);
            const UInt32 completed = *reinterpret_cast<const UInt32*>(c + 0x84);
            auto* const  stampPtr  = *reinterpret_cast<UInt32* const*>(c + 0xC0);
            // 只有落在内核地址区间才解引用，避免字段语义漂移时把探针本身变成崩溃点。
            UInt32 stamp = 0xFFFFFFFFU;
            if (stampPtr != nullptr && reinterpret_cast<UInt64>(stampPtr) >= 0xFFFFFF8000000000ULL) {
                stamp = *stampPtr;
            }
            SYSLOG("VCN", "%s channel[%u] idx=%u submitted=0x%X completed=0x%X hwStamp=0x%X", who, i, index,
                   submitted, completed, stamp);
        }
    }

    void observeReset(const char* who, void* self, UInt32 mask, UInt64 caller, mach_vm_address_t slide)
    {
        const auto count = __atomic_fetch_add(&resetHwCount, 1U, __ATOMIC_RELAXED) + 1;
        const auto offset =
            (caller >= slide && slide != 0) ? static_cast<UInt32>(caller - slide) : 0xFFFFFFFFU;
        NRed::singleton().setProp32("NRedVCNResetHWCount", count);
        NRed::singleton().setProp32("NRedVCNResetHWMask", mask);
        NRed::singleton().setProp32("NRedVCNResetHWIsVcn", isVcnEngine(self) ? 1 : 0);
        // 复位发起点的 kext 内偏移：这是"谁把我们推到复位"的唯一线索，
        // VCN0Dec 与 computeUQ7 两条风暴都汇到这里。
        NRed::singleton().setProp32("NRedVCNResetHWCallerOffset", offset);
        // 复位瞬间把通道级统计一起存下来：能直接看出复位前有没有观测到超时。
        NRed::singleton().setProp32("NRedVCNResetHWStampTimeouts",
                                    __atomic_load_n(&stampTimeouts, __ATOMIC_RELAXED));
        NRed::singleton().setProp32("NRedVCNResetHWSubmits", __atomic_load_n(&submitSeen, __ATOMIC_RELAXED));
        SYSLOG("VCN", "%s caller=+0x%X mask=0x%X isVcn=%u timeouts=%u count=%u", who, offset, mask,
               isVcnEngine(self) ? 1 : 0, __atomic_load_n(&stampTimeouts, __ATOMIC_RELAXED), count);
        if (count <= 8) { dumpVcnChannelState(who); }
    }

    bool resetHardwareX5000(void* self, UInt32 mask)
    {
        using Reset  = bool (*)(void*, UInt32);
        auto  original = reinterpret_cast<Reset>(resetHwX5000Original);
        if (original == nullptr) { return false; }
        observeReset("resetHW-X5000", self, mask,
                     reinterpret_cast<UInt64>(__builtin_return_address(0)), slideX5000);
        return original(self, mask);
    }

    bool resetHardwareX6000(void* self, UInt32 mask)
    {
        using Reset  = bool (*)(void*, UInt32);
        auto  original = reinterpret_cast<Reset>(resetHwX6000Original);
        if (original == nullptr) { return false; }
        observeReset("resetHW-X6000", self, mask,
                     reinterpret_cast<UInt64>(__builtin_return_address(0)), slideX6000);
        return original(self, mask);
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
        resolve(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel16timestampUpdatedEv", tsUpdateX6000, slide, size);
        resolve(patcher, id, "__ZN27AMDRadeonX6000_AMDHWChannel15checkForHwStampEj", checkHwStampX6000, slide, size);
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

        // 4) 复位发起链观测（-NRedVCNResetProbe）：只计数 + 抓通道状态，不改语义。
        if (resetProbe) {
            bool probed = resolve(patcher, id, "__ZN26AMDRadeonX6000_AMDHardware13resetHardwareEj",
                                  resetHwX6000Original, slide, size);
            if (probed) {
                KernelPatcher::RouteRequest route{"__ZN26AMDRadeonX6000_AMDHardware13resetHardwareEj",
                                                  resetHardwareX6000, resetHwX6000Original};
                probed = patcher.routeMultiple(id, &route, 1, slide, size);
                patcher.clearError();
            }
            NRed::singleton().setProp32("NRedVCNResetProbeX6000", probed ? 1 : 0);
            SYSLOG("VCN", "X6000 resetHardware probe=%u", probed);
        }
        return true;
    }

}    // namespace

void VCN::init()
{
    // -NRedNoVCNEngine：仅关闭本地 VCN 引擎分配（保留用户态补丁），用于在旧系统上二分定位挂死来源。
    requested = checkKernelArgument("-NRedVideoFix") && !checkKernelArgument("-NRedNoVCNEngine");
    // -NRedNoVCNStormGuard：只关闭印章超时观测计数，不影响驱动自身的复位语义。
    stampObserver = !checkKernelArgument("-NRedNoVCNStormGuard");
    // 回收被跳过 replay CB 的提交钩子默认关闭：它会在提交返回后强推通道时间戳，
    // 属于经验补丁，打开用 -NRedVCNSkipRetire。
    skipRetire = checkKernelArgument("-NRedVCNSkipRetire") && !checkKernelArgument("-NRedNoVCNSkipRetire");
    // 复位发起链观测默认关：它只读数不改行为，但会在复位瞬间多打几行日志。
    resetProbe = checkKernelArgument("-NRedVCNResetProbe");
    // 滞后救援默认关：它会在原生等满超时后推进印章（落后 ≤8），属于行为改动，必须显式开启。
    retireRescue = checkKernelArgument("-NRedVCNRetireRescue");
    // 提交侧卡死看门狗默认关：它会主动补完成印章，属于行为改动，必须显式开启。
    stallWatch = checkKernelArgument("-NRedVCNStallWatch");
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
        // 事件机 waitForStamp 是所有通道共用的全局等待点，"连续超时后直接返回成功"
        // 无法按通道区分。2026-12-14 实测：装上后 computeUQ7（WindowServer 合成 kernel）
        // 被误判完成，登录界面花屏并复位。因此这里只保留探测，不安装路由；
        // 等按通道号限定、且能证明不会误伤 compute 的版本再恢复。
        NRed::singleton().setProp32("NRedVCNEventStampHooked", 0);
        SYSLOG("VCN", "event machine waitForStamp left native (global path, no channel-scoped guard)");
        return;
    }

    const auto old = id == kextRadeonX5000.loadIndex;
    if (!old && id != x6000.loadIndex) { return; }
    // 复位探针要把调用点折算成 kext 内偏移，这里记下两套 kext 各自的 slide。
    if (old) { slideX5000 = slide; }
    else { slideX6000 = slide; }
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
        // 先记录 X5000 VCN 引擎自己的通道，waitForHwStamp 只对白名单内的对象做重同步。
        if (ok && resolve(patcher, id, "__ZN30AMDRadeonX5000_AMDVCN2HWEngine12initHardwareE21eAMDAccelVideoChannel",
                          initHardwareX5000Original, slide, size)) {
            resolve(patcher, id, "__ZN26AMDRadeonX5000_AMDHWEngine12getHWChannelE18_eAMD_HW_RING_TYPE",
                    getHwChannelX5000, slide, size);
            KernelPatcher::RouteRequest route{
                "__ZN30AMDRadeonX5000_AMDVCN2HWEngine12initHardwareE21eAMDAccelVideoChannel",
                initHardwareX5000, initHardwareX5000Original};
            if (!patcher.routeMultiple(id, &route, 1, slide, size)) {
                patcher.clearError();
                SYSLOG("VCN", "X5000 initHardware hook failed");
            }
        }
        // VCN0Dec 通道实际是 AMDRadeonX5000_AMDHWChannel 的实例（崩溃报告与 20:47 的
        // "channel 12 VCN0Dec event timeout" 均来自 X5000），而 X6000 那套守卫挂不到它上面。
        // 这里补齐 X5000 的 waitForHwStamp：超时后用原生 timestampUpdated 重同步硬件印章。
        NRed::singleton().setProp32("NRedVCNX5000WaitHooked", 0);
        if (ok && resolve(patcher, id, "__ZN27AMDRadeonX5000_AMDHWChannel14waitForHwStampEj",
                          waitX5000Original, slide, size)) {
            resolve(patcher, id, "__ZN27AMDRadeonX5000_AMDHWChannel16timestampUpdatedEv", tsUpdateX5000, slide,
                    size);
            resolve(patcher, id, "__ZN27AMDRadeonX5000_AMDHWChannel15checkForHwStampEj", checkHwStampX5000, slide,
                    size);
            KernelPatcher::RouteRequest route{"__ZN27AMDRadeonX5000_AMDHWChannel14waitForHwStampEj",
                                              waitX5000Repair, waitX5000Original};
            if (!patcher.routeMultiple(id, &route, 1, slide, size)) {
                patcher.clearError();
                SYSLOG("VCN", "X5000 waitForHwStamp hook failed");
            }
            else {
                NRed::singleton().setProp32("NRedVCNX5000WaitHooked", 1);
                SYSLOG("VCN", "X5000 waitForHwStamp hook installed");
            }
        }
        // 解码 CB 的丢弃只在 X5000 这条实现上能看到：此前 skip-retire 只挂在 X6000 的同名函数上，
        // 而 VCN0Dec 是 X5000 通道，等于一直在看一条没人走的路径。
        NRed::singleton().setProp32("NRedVCNSkipRetireX5000", 0);
        if (skipRetire && ok) {
            bool subOk = resolve(patcher, id,
                                 "__ZN27AMDRadeonX5000_AMDHWChannel19submitCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
                                 submitX5000Original, slide, size);
            if (subOk) {
                KernelPatcher::RouteRequest route{
                    "__ZN27AMDRadeonX5000_AMDHWChannel19submitCommandBufferEP30AMD_SUBMIT_COMMAND_BUFFER_INFO",
                    submitCommandBufferX5000, submitX5000Original};
                subOk = patcher.routeMultiple(id, &route, 1, slide, size);
                patcher.clearError();
            }
            NRed::singleton().setProp32("NRedVCNSkipRetireX5000", subOk ? 1 : 0);
            SYSLOG("VCN", "X5000 submitCommandBuffer skip-retire=%u", subOk);
        }
        // VCN0Dec 实际是 X5000 的通道：复位发起点也在这套 kext 上，探测只挂这里。
        if (ok && resetProbe) {
            bool probed = resolve(patcher, id, "__ZN26AMDRadeonX5000_AMDHardware13resetHardwareEj",
                                  resetHwX5000Original, slide, size);
            if (probed) {
                KernelPatcher::RouteRequest route{"__ZN26AMDRadeonX5000_AMDHardware13resetHardwareEj",
                                                  resetHardwareX5000, resetHwX5000Original};
                probed = patcher.routeMultiple(id, &route, 1, slide, size);
                patcher.clearError();
            }
            NRed::singleton().setProp32("NRedVCNResetProbeX5000", probed ? 1 : 0);
            SYSLOG("VCN", "X5000 resetHardware probe=%u", probed);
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
