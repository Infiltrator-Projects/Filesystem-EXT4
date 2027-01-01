# Filesystem-EXT4

## Offline engineering handbook

The [EXT4 handbook](docs/EXT4.pdf) explores **Extent trees and feature negotiation**. Its 44 pages include a worked image, annotated source, field tables, I/O traces, recovery exercises and a linked index.

The lab pins the provider source at [dbc42860c13f](https://github.com/Infiltrator-Projects/Filesystem-EXT4/tree/dbc42860c13fe9fd31ac0abed4d2f07db02d2f81). It exercises the stated geometry. The project’s qualification limits still apply.

Save the original PDF and extract the attached `workshop.zip`. With the Linux development tools listed in the lab, run these commands from the checkout root using a fresh study directory.

```sh
mkdir study
pdfdetach -save 1 -o study/workshop.zip docs/EXT4.pdf
cd study
unzip -q workshop.zip
sh run.sh
python3 construct.py empty
python3 construct.py example
cmp example.img specimen.img
```

The Python constructors use the recorded sector placements for this example. The separate compiled exercise calculates the layout through the formatter. Both work on new regular files without network access. See `START.txt` and `ORIGIN` in the attachment for prerequisites and source revisions.

## Checksummed Linux volumes

The hosted driver can edit single-link regular files in a one-block root directory on a clean 4 KiB EXT4 volume with 64-byte group descriptors, flex groups, metadata checksums and a clean internal journal. The first group must contain the namespace, with at most four initialised direct extents per file. Data extents can lie in any initialised block group. The driver checks all block maps against inode ownership, journal blocks, inode tables and sparse backup metadata. Replacement data needs contiguous free blocks in initialised groups.

The driver verifies data before publishing new block pointers. It marks the primary superblock unclean during metadata writes. An interrupted update requires a native filesystem check. Journal replay and relocation remain confined to the existing formatter profile. The firmware reader remains read-only.

## Mandatory original operating-system compatibility

**Modern implementation; original filesystem behaviour; complete native compatibility.** This is a binding engineering requirement for this provider, not a claim that qualification is already complete.

- The authoritative target is the original on-disk format and the original operating system(s) for each supported historical version and variant. Use original specifications, manuals, reference implementations and observed original-system behaviour; a modern driver or utility is an independent oracle, not a substitute for the original system.
- Media created or modified by the Common V2 provider must be recognised and usable by the original system, and original-system media must be usable by the provider. Verify bidirectional creation, reading, writing, modification, remounting and native checking/repair wherever applicable. For non-file formats, apply the equivalent native lifecycle and semantics.
- Preserve native signatures, structures, allocation rules, metadata, names, limits, feature flags, ordering, recovery semantics and variant boundaries. Implement every applicable original feature; do not invent unsupported features or silently substitute another format. Default to the original-compatible profile; later legitimate native variants must be explicitly selected where necessary.
- Better algorithms, caching, memory management, indexing, allocation and defragmentation are encouraged only when their externally observable behaviour and resulting media remain fully compatible. No private on-disk journals, reserved-field markers, proprietary extensions or modernised format semantics. Do not consume reserved space contrary to original rules.
- The production implementation remains the canonical Common V2 shared object; no kernel VFS/FUSE, external formatter or alternate production engine may substitute for it. External implementations may be used as independent test oracles only.
- Qualification must include original-system interoperability on genuine hardware or an authentic original OS running in emulation/virtualisation, including both media origins, native limits and variants, and applicable native recovery/maintenance. Record OS/version, geometry, exact source revision, operations, evidence and limitations. Modern-tool exchange, internal tests, packaging, and publication are separate evidence; none alone establishes original-system parity. Never weaken tests or report unsupported operations as successful.
- Treat any discovered incompatibility as a defect, even after a stable release. Keep implementation completion, original-system interoperability and release status distinct; explicitly record unverified scope and do not claim full compatibility before it is demonstrated.


## 1. Purpose and format scope

Fourth extended filesystem with extent-backed namespace and metadata integrity. This repository owns the format-specific implementation of `EXT4.so` for InfiltratorOS.

## 2. On-disk architecture and invariants

Block groups, inode and extent trees, feature flags and metadata checksums determine interpretation. The reader validates clean EXT4 media with 1, 2 or 4 KiB blocks; it handles sparse ranges and symbolic links, rejecting layouts requiring replay or unsupported features.

## 3. Common V2 implementation and capabilities

Hosted and freestanding CORE supports probe, mount/unmount, stat, list and read; VOLUME query/label and METADATA mode/UID/GID are exposed. The hosted provider also supports format, allocation and extent maps. On its clean 4 KiB profile it supports file creation, same-file writes and appends, allocation checks, relocation and growth spacing. The offline editor requires a single-block root directory of regular files in group zero with at most four initialized extents each. The upper bound for a write is 32,768 file blocks. Available contiguous space and root directory capacity can impose lower limits. Native formatting requires a unique volume identity before writes. The canonical entry point is `infiltrator_filesystem_api_v2`. Consumers must negotiate the actual profile and operation masks and use bounded, partition-relative host I/O. A source-level callback does not by itself establish that every format variant or host profile is qualified.

## 4. Integrity, mutation, allocation and recovery

Preflight checks the journal, inode and block bitmaps, descriptor counters and file ownership. Copies are compared before switching the inode extents. The primary superblock stays unclean during metadata publication. An interrupted update can require an offline filesystem check. Journal replay and arbitrary external EXT4 write profiles remain outside this editor. For destructive operations, require the applicable exclusive writable host, durability contract and format-specific validation. Never silently substitute a kernel or FUSE driver or treat a rejected or unavailable operation as success. Preserve original disk-format semantics; relocation and recovery are separate from ordinary file I/O.

## 5. Build, installation and release

The target installation is `/System/Libraries/Filesystems/ext4.so` and `/System/Resources/Manuals/Filesystems/ext4.pdf`. The project release policy is a portable amd64 DEB and a CPU-native source-first RUN, with GitHub's automatic source archive; do not treat this policy statement as verification of the current installer payload. The release workflow is the authoritative executable build and package specification. Historical adapters and test artifacts are not additional production filesystem authorities.

## 6. Qualification and limitations

[Recorded qualification workflow](https://github.com/Infiltrator-Projects/Filesystem-EXT4/actions/runs/45520268651) · [Current workflows](https://github.com/Infiltrator-Projects/Filesystem-EXT4/actions?query=branch%3Amain). A successful workflow establishes the tested scope only, not complete original-format parity, physical-media crash safety, or production BOOT/kernel integration. Use disposable images for destructive qualification.

## 7. Technical references and provenance

- [Production provider implementation](module/firmware/ext4.c)
- [Native design](native/filesystems/ext4/DESIGN.md)
- [Migration and source history](MIGRATION_STATUS.md)
- [Earlier compact edition drawing source](docs/EXT4.pdfstreams) and [PDF](docs/EXT4.pdf)
- [Project philosophy](docs/PHILOSOPHY.md)
- [Common ABI](https://github.com/Infiltrator-Projects/Libraries)

The original-format reference and historical migration notes describe different evidence from the current production provider. When descriptions disagree, the current exported descriptor, implementation, executable tests and exact-revision release evidence take precedence.

The [engineering reference](docs/EXT4-TECHNICAL-REFERENCE.md) adds field-level format guidance. Previous EXT2 and EXT3 PDFs are retained under [historical documentation](docs/historical/README.md) and are not EXT4 package resources.

The offline writer supports regular-file rename, truncate and removal within the supported update profile. Release qualification exercises these operations on both installed builds with 512-byte and 4096-byte logical sectors.
