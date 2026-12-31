// Metal driver shader-engine topology fix for Vega APUs.
//
// `AMDRadeonX5000MTLDriver` is only shipped inside the dyld shared cache. Its `_gfx9_HwInfoInitData`
// hardcodes four shader engines in all three Vega ASIC branches (gpuFamily 0x8D, 0x8E, 0x8F), while
// the APUs NRed supports have one shader engine. The record therefore ends up with
// `rec+0x64 = rec+0x60 * rec+0x78 * rec+0x80` = 32 compute units instead of 8, and the inflated
// topology is what VideoToolbox's Metal pixel-transfer compute kernels trip over: the wavefront is
// dispatched but never retires, `waitUntilCompleted` blocks forever and, once the command processor
// times out, the driver issues a full asic reset.
//
// The target topology is model data, not a constant. `kTopologies` is the single source of truth for
// the device -> shader-engine count mapping; the patch writes that value, so an APU with two shader
// engines is not silently under-reported as one. If a new device is added to NRed and is not in this
// table, the patch skips it and reports `NRedMTLSE_unsupported` instead of guessing.
//
// The three sites live in the same 4KiB page, so the page is patched while XNU validates it for the
// shared cache: `_cs_validate_page` is called when the page enters the global shared cache vm object,
// and the buffer handed to it is the one every later mapping reads. The page can be reclaimed and
// validated again under memory pressure, so this hook is intentionally idempotent: every validation
// re-checks the page and re-applies any site that reverted to the stock value.
#pragma once
#include <Headers/kern_mach.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <NRed.hpp>
#include <sys/vnode.h>

namespace UserMtlShaderEngine
{

    namespace
    {
        constexpr UInt32 kPageSize    = 0x1000;
        constexpr char   kBootArgOff[] = "-NRedNoMTLSE";
        constexpr char   kBootArgOn[]  = "-NRedMTLSE";

        struct ModelTopology
        {
            UInt16      deviceID;
            UInt8       shaderEngines;
            UInt8       expectedSites;
            const char* name;
        };

        // Keep this table aligned with X5000::wrapSetupAndInitializeHWCapabilities. The SE value is a
        // hardware property of the model; the site count is a property of the `_gfx9_HwInfoInitData`
        // shape on the supported macOS versions.
        constexpr ModelTopology kTopologies[] = {
            {0x15D8, 1, 3, "Picasso"},
            {0x15DD, 1, 3, "Raven"},
            {0x164C, 1, 3, "Renoir"},
            {0x1636, 1, 3, "Renoir"},
            {0x15E7, 1, 3, "Green Sardine"},
            // Renoir / Green Sardine / Barcelo / Cezanne (0x1638) are all the same GC IP (gfx90c):
            // one shader engine, two shader arrays, four CUs each, eight CUs total. The engine count is
            // a property of that IP block, not of the CPU generation, so Cezanne stays at one engine.
            // Verify the value on real silicon through the NRedHwSE runtime property (probe below in
            // AMDGFX9DCNDisplay::init reads GB_ADDR_CONFIG's NUM_SE field).
            {0x1638, 1, 3, "Cezanne"},
        };

        // `movl $4, 0x78(%rdi)` -> the model's shader-engine count.
        const UInt8 kSitePrefix[] = {0xC7, 0x47, 0x78};

        // Page fingerprint, taken from the Vega10 branch of `_gfx9_HwInfoInitData`:
        //   mov 0xAC(%rdi),%eax / cmp $0x13,%r8d / ja +0x45 / movl $0x8D,(%rdi)
        //   movl $4,0x78(%rdi) / vmovups <rip>
        // The rip-relative displacement and the immediate SE byte are wildcards, so the same
        // fingerprint matches both the stock page and a page that was patched earlier.
        const UInt8 kContext[] = {
            0xAC, 0x00, 0x00, 0x00, 0x41, 0x83, 0xF8, 0x13, 0x77, 0x45, 0xC7, 0x07, 0x8D, 0x00, 0x00, 0x00,
            0xC7, 0x47, 0x78, 0x04, 0x00, 0x00, 0x00, 0xC5, 0xF8, 0x28, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC5,
        };
        const UInt8 kMask[] = {
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
            0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0xFF,
        };

        mach_vm_address_t orgCsValidatePage{0};
        mach_vm_address_t orgCsValidateRange{0};
        bool              enabled{true};
        const ModelTopology* topology{nullptr};
        UInt8             targetSE{0};
        UInt8             expectedSites{0};
        UInt32            pageHits{0};
        UInt32            repatchCount{0};
        UInt32            siteMismatch{0};
        UInt32            writeFailures{0};

        inline const ModelTopology* findTopology(const UInt16 deviceID)
        {
            for (const auto& entry : kTopologies) {
                if (entry.deviceID == deviceID) { return &entry; }
            }
            return nullptr;
        }

        // 长度必须由调用方给：cs_validate_page 约定单页 4KiB，但不能靠猜。
        inline bool pageMatches(const UInt8* const bytes, const UInt32 length)
        {
            if (bytes == nullptr || length < sizeof(kContext)) { return false; }
            for (UInt32 offset = 0; offset + sizeof(kContext) <= length; offset++) {
                bool matches = true;
                for (UInt32 index = 0; index < sizeof(kContext); index++) {
                    if ((bytes[offset + index] & kMask[index]) != (kContext[index] & kMask[index])) {
                        matches = false;
                        break;
                    }
                }
                if (matches) { return true; }
            }
            return false;
        }

        // Only the shared cache carries the Metal driver; everything else is left untouched.
        inline bool isSharedCache(const void* const vnode)
        {
            const char* const name = vnode_getname(static_cast<vnode_t>(const_cast<void*>(vnode)));
            if (name == nullptr) { return false; }
            const bool shared = strstr(name, "dyld_shared_cache") != nullptr;
            vnode_putname(name);
            return shared;
        }

        void patchPage(const void* const data, const UInt32 length, const void* const vnode)
        {
            if (topology == nullptr || targetSE == 0 || data == nullptr || vnode == nullptr) { return; }
            if (length < 7) { return; }
            if (!isSharedCache(vnode)) { return; }

            const auto* const bytes = static_cast<const UInt8*>(data);
            if (!pageMatches(bytes, length)) { return; }

            __atomic_fetch_add(&pageHits, 1U, __ATOMIC_RELAXED);

            UInt32 seen    = 0;
            UInt32 pending = 0;
            for (UInt32 offset = 0; offset + 7 <= length; offset++) {
                if (memcmp(bytes + offset, kSitePrefix, sizeof(kSitePrefix)) != 0) { continue; }
                if (bytes[offset + 4] != 0 || bytes[offset + 5] != 0 || bytes[offset + 6] != 0) { continue; }
                seen++;
                if (bytes[offset + 3] != targetSE) { pending++; }
            }

            if (seen == 0) {
                NRed::singleton().setProp32("NRedMTLSE_state", 3);
                SYSLOG("MTLSE", "%s: page fingerprint matched but no SE sites were found", topology->name);
                return;
            }
            if (seen != expectedSites) {
                __atomic_fetch_add(&siteMismatch, 1U, __ATOMIC_RELAXED);
                NRed::singleton().setProp32("NRedMTLSE_state", 4);
                NRed::singleton().setProp32("NRedMTLSE_sites", seen);
                SYSLOG("MTLSE", "%s: expected %u SE sites, found %u; refusing to patch", topology->name,
                       expectedSites, seen);
                return;
            }

            if (pending == 0) {
                NRed::singleton().setProp32("NRedMTLSE_state", 2);
                NRed::singleton().setProp32("NRedMTLSE_sites", seen);
                return;
            }

            if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS) {
                if (__atomic_fetch_add(&writeFailures, 1U, __ATOMIC_ACQ_REL) == 0) {
                    NRed::singleton().setProp32("NRedMTLSE_state", 5);
                    SYSLOG("MTLSE", "Failed to disable kernel write protection");
                }
                return;
            }

            UInt32 replaced = 0;
            for (UInt32 offset = 0; offset + 7 <= length; offset++) {
                if (memcmp(bytes + offset, kSitePrefix, sizeof(kSitePrefix)) != 0) { continue; }
                if (bytes[offset + 4] != 0 || bytes[offset + 5] != 0 || bytes[offset + 6] != 0) { continue; }
                if (bytes[offset + 3] == targetSE) { continue; }
                const_cast<UInt8*>(bytes)[offset + 3] = targetSE;
                replaced++;
            }

            MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);

            if (replaced != 0) {
                if (__atomic_load_n(&pageHits, __ATOMIC_ACQUIRE) > 1) {
                    __atomic_fetch_add(&repatchCount, 1U, __ATOMIC_RELAXED);
                }
                NRed::singleton().setProp32("NRedMTLHwInfoApplied", seen);
                NRed::singleton().setProp32("NRedMTLSE_sites", seen);
                NRed::singleton().setProp32("NRedMTLSE_patchedNow", replaced);
                NRed::singleton().setProp32("NRedMTLSE_pageHits", __atomic_load_n(&pageHits, __ATOMIC_ACQUIRE));
                NRed::singleton().setProp32("NRedMTLSE_repatch",
                                            __atomic_load_n(&repatchCount, __ATOMIC_ACQUIRE));
                NRed::singleton().setProp32("NRedMTLSE_state", 1);
                SYSLOG("MTLSE", "%s: patched %u site(s) to SE=%u (page hit %u)", topology->name, replaced,
                       targetSE, pageHits);
            }
        }

        void wrapCsValidatePage(void* const vnode, void* const pager, const UInt64 pageOffset, const void* const data,
                                int* const validated, int* const tainted, int* const nx)
        {
            FunctionCast(wrapCsValidatePage, orgCsValidatePage)(vnode, pager, pageOffset, data, validated, tainted,
                                                                nx);
            // A rejected page must never be turned into a valid looking one.
            // cs_validate_page 每次校验一页（4KiB），长度按此契约传入。
            if (validated != nullptr && *validated != 0) { patchPage(data, kPageSize, vnode); }
        }

        boolean_t wrapCsValidateRange(void* const vnode, void* const pager, const UInt64 pageOffset,
                                      const void* const data, const UInt64 dataSize, unsigned* const tainted)
        {
            const auto result = FunctionCast(wrapCsValidateRange, orgCsValidateRange)(vnode, pager, pageOffset, data,
                                                                                      dataSize, tainted);
            if (result == 0 || data == nullptr || topology == nullptr) { return result; }

            const auto* const bytes = static_cast<const UInt8*>(data);
            for (UInt64 offset = 0; offset < dataSize; offset += kPageSize) {
                const UInt64 remaining = dataSize - offset;
                const auto   chunk     = remaining < kPageSize ? static_cast<UInt32>(remaining) : kPageSize;
                patchPage(bytes + offset, chunk, vnode);
            }

            return result;
        }
    }    // namespace

    inline void init()
    {
        // 与项目其它开关一致用 checkKernelArgument，不传空缓冲区给 PE_parse_boot_argn。
        if (checkKernelArgument(kBootArgOff)) {
            enabled = false;
        }
        else if (checkKernelArgument(kBootArgOn)) {
            enabled = true;
        }
    }

    inline void processPatcher(KernelPatcher& patcher)
    {
        init();
        if (!enabled) {
            SYSLOG("MTLSE", "Disabled through boot argument");
            return;
        }

        topology = findTopology(NRed::singleton().getDeviceID());
        if (topology == nullptr) {
            NRed::singleton().setProp32("NRedMTLSE_unsupported", 1);
            SYSLOG("MTLSE", "No topology entry for device 0x%X; skipping",
                   NRed::singleton().getDeviceID());
            return;
        }

        targetSE     = topology->shaderEngines;
        expectedSites = topology->expectedSites;
        NRed::singleton().setProp32("NRedMTLSE_supported", 1);
        NRed::singleton().setProp32("NRedMTLSE_targetSE", targetSE);
        NRed::singleton().setProp32("NRedMTLSE_expectedSites", expectedSites);
        SYSLOG("MTLSE", "Model %s (0x%X): target SE=%u, expecting %u sites", topology->name,
               topology->deviceID, targetSE, expectedSites);

        KernelPatcher::RouteRequest pageRequest{"_cs_validate_page", wrapCsValidatePage, orgCsValidatePage};
        if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &pageRequest, 1)) {
            SYSLOG("MTLSE", "Failed to route _cs_validate_page (%d)", static_cast<int>(patcher.getError()));
            patcher.clearError();
            return;
        }

        KernelPatcher::RouteRequest rangeRequest{"_cs_validate_range", wrapCsValidateRange, orgCsValidateRange};
        if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &rangeRequest, 1)) {
            DBGLOG("MTLSE", "Failed to route _cs_validate_range (%d), continuing without it",
                   static_cast<int>(patcher.getError()));
            patcher.clearError();
        }

        SYSLOG("MTLSE", "Installed the shared cache shader-engine patcher");
    }

}    // namespace UserMtlShaderEngine
