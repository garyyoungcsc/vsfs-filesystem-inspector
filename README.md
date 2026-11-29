
# VSFS File System Inspector

A read-only file system consistency checker written in C for
CSC 139 Operating Systems at California State University,
Sacramento.

## Overview

This program examines a simplified virtual file system (VSFS)
stored in a binary disk image. It displays directory entries,
examines inode and block allocation information, and detects
corruption without modifying the original disk image.

## Features

- Validates the file system superblock.
- Recursively explores directories.
- Displays file paths, inode numbers, sizes, and link counts.
- Inspects direct and single-indirect block pointers.
- Detects invalid and duplicate block references.
- Checks inode and data allocation bitmaps.
- Detects orphaned inodes and leaked blocks.
- Validates inode link counts.
- Reports directory cycles and dangling directory entries.

## Technical Design

The inspector uses a four-stage approach:

1. **Superblock validation:** Verifies the file system's magic
   number and layout information.
2. **Directory traversal:** Reads directory entries and counts
   references to each inode.
3. **Block inspection:** Examines direct pointers and the
   single-indirect pointer block.
4. **Consistency checking:** Compares inode metadata,
   directory references, and block allocation information.

### Important Design Decision

Multiple hard links can refer to the same inode and its data.

The program counts directory references separately from
physical block ownership. Each allocated inode's blocks are
checked once, preventing false duplicate-block errors when
multiple filenames reference the same file.

The program also checks block-pointer bounds before using
them to access allocation and reference arrays.

## Project Structure

- `statimg.c` - Main C implementation.
- `vsfs.h` - VSFS data structures and constants.
- `Makefile` - Build and testing commands.
- `test_imgs/` - Sample clean and corrupted disk images.
- `.gitignore` - Excludes compiled files and temporary data.

## Requirements

- Linux or Ubuntu
- GCC with C11 support
- GNU Make
- Valgrind (optional, for memory checking)

## Build Instructions

Clone this repository and enter its directory.

Compile the inspector:

```bash
make
```

Run it on a clean disk image:

```bash
./statimg test_imgs/clean.img
```

The program prints directory entries followed by:

```text
STATUS clean
```

Run the provided test suite:

```bash
make test
```

The corrupted test images intentionally cause the inspector
to return a nonzero exit status. These failures are expected.

Run Valgrind:

```bash
make test-valgrind
```

Remove the compiled executable:

```bash
make clean
```

## Testing and Verification

Testing included a clean disk image and deliberately
corrupted disk images.

Examples of corruption detected include:

| Test Image | Detected Problem |
|---|---|
| clean.img | No corruption |
| bad_magic.img | Invalid superblock |
| cycle.img | Directory cycle |
| dir_links.img | Dangling entry and incorrect link count |
| dup_block.img | Duplicate block reference |
| leak_block.img | Allocated but unreferenced block |
| orphan.img | Inode bitmap mismatch and orphan inode |
| unmarked_block.img | Referenced block not marked allocated |

### Example Output

Running the inspector on `leak_block.img` produces:

```text
ERROR leaked_block block=25
STATUS corrupt errors=1
```

This indicates that block 25 was marked allocated, but no
allocated inode referenced it.

### Memory Verification

The clean disk image was also tested under Valgrind on Ubuntu.

The reported results included:

```text
All heap blocks were freed -- no leaks are possible
ERROR SUMMARY: 0 errors from 0 contexts
```

## What I Implemented vs. Provided Code

This project was completed as part of CSC 139.

**Instructor-provided materials:**
- VSFS format and project requirements.
- `vsfs.h` definitions.
- The supplied Makefile and disk-image test suite.
- Starter code and function scaffolding.

**Implementation work:**
- Superblock validation.
- Recursive directory walking and reference counting.
- Direct and indirect block inspection.
- Inode and block consistency checks.
- Corruption reporting and additional input validation.
- Compilation, functional testing, and memory verification.

The project was developed incrementally with guided
assistance and tested using the supplied disk images.

## Limitations and Future Improvements

The inspector supports the simplified VSFS format defined
for the course rather than arbitrary ext4 or FAT32 images.

Potential improvements include more detailed diagnostic
summaries and reporting the exact structures associated
with each detected inconsistency.

## Attribution

Developed for CSC 139 Operating Systems at California
State University, Sacramento.

The course instructor explicitly permitted public
publication of the provided project scaffolding and
test materials with appropriate attribution.
