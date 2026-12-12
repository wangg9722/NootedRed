# 249 running build source snapshot

This branch is a source snapshot of the NootedRed kext currently running on 249.
It is intentionally an independent snapshot branch, not a continuation of `master`.

## Build identity

- Host: 249, iMac Pro, macOS 26.7.3 (25G342), AMD Renoir
- Kext: `org.ChefKiss.NootedRed` 0.9.8
- Loaded UUID: `6B7E8C9D-5F9D-329E-9F9A-39507719222C`
- Binary md5: `27709b78e5821b84de2848760597fc20`
- Built with Xcode 26.5 on 249

## Source lineage

```text
mtlse-model-adaptive commit baa364f
└─ nred/v1se-vcnfix 91a1799 (gfx9_HwInfoInitData SE 4->1)
   └─ 70310fb (import of the then-running v1 worktree)
      └─ 8e93e82 (old master)
```

The tree also includes the uncommitted `NootedRed/VCN.cpp` change that was present in the
build worktree: the VCN `submitCommandBuffer` hook that retires skipped replay command buffers
(`NRedVCNSkipReplayRetired`, `-NRedNoVCNSkipRetire`).

## Notes

- `UserMtlShaderEngine.hpp` is the model-adaptive SE topology patch: per-device target SE,
  idempotent page re-patching, and `NRedMTLSE_*` observability.
- `research/`, `out/`, `build/`, `build-model/`, `.env` and local deploy scripts are excluded.
- This snapshot is not based on `wangg9722/master`; `master` is 67 commits ahead of the
  original `8e93e82` baseline at snapshot time.
