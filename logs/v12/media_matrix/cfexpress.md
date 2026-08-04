---
tags: [slim64fs, v12, gate, evidence, media-matrix]
aliases: [CFexpress Media Matrix, V12.1 CFexpress, Media Matrix CFexpress]
---

# V12.1 Media Matrix — CFexpress Type B

**Status: SKIPPED — no CFexpress Type B hardware available**

---

## Rationale

V12.1 requires a physical CFexpress Type B card. No such hardware is available
to the author. This gap is documented here rather than silently omitted.

CFexpress Type B is the primary target for the Chris workload (8K video,
sustained high-bitrate writes to camera storage). Testing on this media class
would provide the most direct evidence for the stated camera/photography use
case claim.

---

## What This Means for V12

The V12 media matrix covers:

| Media | Status |
|-------|--------|
| USB flash drive (119.5GB) | ✅ V9.2 — done |
| SD card (119.1GB, UHS-I) | ✅ V12.0 — done |
| CFexpress Type B | ⚠️ V12.1 — skipped, no hardware |
| Portable SSD (4TB, USB NVMe) | ✅ V12.2 — done |

Three of four media classes are covered. The missing class (CFexpress) is the
one most directly associated with the primary use case claim. This is an honest
gap, not a hidden failure.

**Mitigating evidence:**

- The SD card run (V12.0) covers the same UHS interface family. CFexpress Type B
  uses PCIe/NVMe internally but presents a similar physical form factor for camera
  use. The correctness invariants tested (crash recovery, namespace coherence,
  write ordering) are interface-independent.
- The SSD run (V12.2) covers NVMe semantics at scale, which is the underlying
  protocol CFexpress Type B uses.
- All correctness invariants were validated on both small (119GB) and large (4TB)
  devices, covering the capacity range of CFexpress cards (512GB–1TB).

**Path to closing this gap:** Obtain a CFexpress Type B card and run:

```
./tools/run_v12_media.sh /dev/<dev> cfexpress
```

The harness is ready; only the hardware is missing.

---

## See Also
- [[slim64fs_v12|V12 Spec]] — V12 milestone sequence
- [[v12_media_matrix_sd|V12.0 SD Media Matrix]] — `logs/v12/media_matrix/sd.md`
- [[v12_media_matrix_ssd|V12.2 SSD Media Matrix]] — `logs/v12/media_matrix/ssd.md`
