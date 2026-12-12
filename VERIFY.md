# Build verification (2026-12-12)

Rebuilt from this `hc249` snapshot on 249 with Xcode 26.5:

```bash
xcodebuild -project NootedRed.xcodeproj -scheme NootedRed \
  -configuration Release -derivedDataPath build-verify build
```

## Result

| Item | Running build | Rebuilt from hc249 |
| --- | --- | --- |
| Binary size | 2,915,664 | 2,915,664 |
| md5 | `27709b78e5821b84de2848760597fc20` | `5f3372281bcc888e6c401e9fa3105a09` |
| LC_UUID | `6B7E8C9D-5F9D-329E-9F9A-39507719222C` | `F60C9A5F-D64A-3508-872C-BFD530D67F01` |

## Byte-level comparison

Parsed both Mach-O files and masked only:

- `LC_UUID` payload at file offset `1160`, length 16
- `LC_CODE_SIGNATURE` payload at file offset `2874928`, length `40736`

After masking those two regions, the two binaries are **byte-for-byte identical**.

```text
masked_equal = True
```

So the rebuilt source produces the same code and data as the binary currently running on 249.
The md5 difference is solely the linker-generated `LC_UUID` and the ad-hoc code signature that covers it.
