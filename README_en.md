# OverlayFS for WinFsp (ovlfs)

> [简体中文](README.md) | English | [![Ask DeepWiki](https://deepwiki.com/badge.svg)](https://deepwiki.com/TRSSo/WinFsp-OverlayFS)

A Windows overlay filesystem built on [WinFsp](https://winfsp.dev). Like Linux OverlayFS, it combines a writable upper layer with a read-only lower layer.

## Testing and feedback

The project has extensive test coverage, including the official WinFsp test suite, multiple filesystem combinations, and portable app scenarios. Some edge cases may still be undiscovered. If you encounter a problem, please [open an issue](https://github.com/TRSSo/WinFsp-OverlayFS/issues/new). [Pull requests](https://github.com/TRSSo/WinFsp-OverlayFS/pulls) with fixes or additional tests are welcome.

## Core semantics

- **Reads:** OverlayFS reads from the upper layer first. If an entry is absent there and not hidden, it falls back to the lower layer.
- **Writes and copy-up:** To modify a lower-only file, OverlayFS copies it to the upper layer. The copy is prepared in the upper root's `\uF03Acopy-up\uF02E` staging directory and published at the target path only after staging succeeds. Subsequent changes go to the upper layer. See [When copy-up happens](#when-copy-up-happens).
- **Alternate data streams (ADS):** If the lower volume supports named streams, copy-up of regular files and directories preserves existing named `$DATA` streams. If any stream cannot be read or created, the copy is not published. If the upper volume supports ADS, the mount supports listing, creating, reading, writing, and deleting file and directory streams. Reading a lower stream does not trigger copy-up, and deleting a stream does not delete the main entry. Streams cannot be renamed independently. The upper volume may reject a directory rename while a named stream in that directory still has an active memory mapping.
- **Extended attributes (EAs):** Copy-up preserves every EA supplied by the lower filesystem, including DwarFS EAs. If an EA cannot be read or written, the copy is not published. With upper-layer EA support, applications can query and set EAs on regular files and directories. Initial EAs and file or stream preallocation are passed to the upper filesystem at creation. Overwrites and replacements are delegated to the upper filesystem and follow its EA and ADS semantics.
- **Deletion and rename:** To hide a lower entry, OverlayFS creates a zero-byte hidden marker with the same name under `\uF03Awhiteout\uF02E` in the corresponding upper parent directory. The first and last characters in the marker directory's name are actual Unicode Private Use Area characters. All names use the same marker layout. OverlayFS marks its own staging and whiteout directories Hidden and System. Existing staging directories are handled during mount cleanup; existing whiteout directories are handled on the next write, without a recursive scan of the upper layer. Failure to set those attributes does not block normal file operations. A deleted lower entry can be replaced at the same path by either a regular file or a directory. A replacement directory retains the parent whiteout and shows only its upper contents. Deleting the replacement or remounting with the same upper does not bring the old lower entry back.
- **Not supported:** SACLs and auditing rules, hard links, and system reparse tags other than those documented here. The mount does not advertise WinFsp's `WslFeatures`, so WSL `FileStatInformation` and `FileStatLxInformation` queries are not available. Ordinary file attribute and EA queries are unaffected.

Renaming a lower-only file requires copy-up. If the current process cannot assign the original owner (for example, `SYSTEM`) to the upper copy, the operation returns `ERROR_INVALID_OWNER` (`0x8007051B`). OverlayFS does not change the owner, relax ACLs, or enable restore privileges. To test a rename, use a lower file created by the current user rather than changing permissions on a system installation file.

For single-user portable applications, mount the DwarFS image on Windows with the WinFsp-FUSE options `-o case_insensitive,uid=-1,gid=-1` and run OverlayFS as the same account. This maps the reported owner and group to the account running DwarFS without changing the source files, image, or host ACLs. This is not suitable for backups that must preserve multiple owners. To retain the owner's write bit inside the image, use `mkdwarfs --chmod=u+w` when building it. DwarFS stays read-only; writes go to the OverlayFS upper layer.

### When copy-up happens

- Eligible regular lower-only files opened write-only (with write-data access and without delete sharing) defer copy-up by default, with no option required. Closing without making changes leaves no upper copy. Read/write opens, opens that share deletion, and ineligible files do not use this path.
- If a deferred file is truncated to zero, OverlayFS truncates the staged file before publication and preserves EAs, ADS, and permissions without copying the old main data stream. Partial writes, nonzero size changes, and metadata changes still perform ordinary copy-up first. Errors such as insufficient upper-layer space may be returned on the first modification rather than on open.
- Eligible native NT `FILE_OVERWRITE` requests use a separate staged overwrite path that can also skip copying the old main stream. Win32 `TRUNCATE_EXISTING` opens first and truncates afterward. It skips copying the old main stream only if that open qualifies for deferred copy-up; a read/write open does not qualify.

### Optional POSIX deletion and rename

Disabled by default. `--posix` enables extended POSIX deletion for regular files, empty directories, symbolic links, and junctions. It also enables extended POSIX rename for regular files, including replacement, and handle-based rename without replacement for ordinary upper-only directories. A name can be reused before the old handle closes; old file handles do not refer to the new object. Deleting a link does not follow its target, and the lower layer remains read-only. POSIX deletion does not support named streams, NFS reparse points, or third-party reparse records; ordinary operations remain available. Mounting with this option fails unless the upper volume advertises POSIX unlink and rename support.

### Symbolic links and reparse points

Existing relative file and directory symlinks that stay within the mount resolve in the merged view. Reads and writes use the merged target, whiteouts still apply to that target, and deleting the link does not delete its target. Subject to Windows symlink permissions, applications can set a relative symlink on an empty upper entry, clear its reparse point, or move an upper link to an unused path provided its target remains inside the mount. Moving a lower relative symlink copies the link itself to its new upper path and hides its old name without altering the lower layer. A lower link's reparse data cannot be edited in place.

When creating an absolute symlink through OverlayFS, only targets under the current mount's absolute path are converted to volume-local targets. They are stored relative to the merged volume root, keep the same target if the link is renamed or the volume is remounted, and are returned as equivalent relative paths when reading reparse data.

An existing lower-layer junction keeps its original target, even if that target is physically under the lower directory. It does not see upper-layer changes to that target. Symlinks and junctions not recognized as volume-local can be queried, written, renamed, or cleared without changing their raw targets. On an ordinary open, Windows resolves supported absolute Windows paths with the caller's permissions, so a link can reach a path outside the mount. Missing or inaccessible targets return the corresponding Windows error. Newly written raw reparse data is stored in private upper-layer records that do not follow the target when opened directly. Relative links that escape the mount are not followed.

Reparse data must comply with Windows format and size limits, and writes are subject to permission checks. NFS and third-party GUID reparse data can be preserved, queried, and modified as metadata. Replacing or clearing a third-party record checks its existing tag and GUID. An ordinary open does not invoke device or third-party handlers. Other system reparse tags are not passed through generically.

## Compatibility and limits

- **Filename case:** Bulk directory enumeration preserves stored case. For an exact filename query, WinFsp uppercases the lookup name. NTFS returns the stored spelling, but DwarFS's Windows FUSE interface may echo the query. An exact lookup can therefore report an uppercase name without changing the stored name or breaking case-insensitive lookup.
- **File IDs:** IDs come from the backing filesystems and are not volume-wide unique IDs assigned by OverlayFS. If a lower file still has an open handle when copied up, WinFsp may still report the lower ID on a write handle while enumeration already reports the upper ID. Old handles still read lower data. Once the handles to the path are closed, a fresh open reports the upper ID.
- **Sparse files:** When the upper supports sparsity, copy-up preserves logical lengths and holes by copying only allocated ranges. The main stream and each named stream are handled independently. If the lower cannot report allocated ranges or the upper cannot mark a stream sparse, OverlayFS falls back to a normal copy. The mount does not expose the FSCTL to create sparse streams. Directory queries preserve the allocation size returned by the backing filesystem; querying an open mounted file can yield an allocation size at least as large as its logical length because of WinFsp. Do not use that value to measure actual disk usage.
- **Flushing:** `FlushFileBuffers` on a file handle is forwarded to its backing handle. A volume flush flushes WinFsp's mount cache but does not separately flush the entire host volume; it does not guarantee host-volume durability.
- **Memory mappings:** If the first mapping is created while a file is still on the lower layer, existing and immediately subsequent mappings on that mount may read old pages after copy-up, even if ordinary reads see new data. For a file that is only mapped for reading and written through normal file I/O, open it through the mount for read/write with `OPEN_EXISTING` (without truncation) and close the handle to complete copy-up before creating the first mapping. This does not refresh any existing mappings.
- **Writable mappings:** Use a read/write handle and `PAGE_READWRITE` for the first mapping. If the first mapping is created from a read-only handle, a later writable view can still write back through that read-only handle, even after an early copy-up. In testing, `FlushViewOfFile` and `FlushFileBuffers` both returned access denied (Win32 error 5), and the changes never reached the upper layer. Check flush results. If an old read-only mapping must stay open, consider replacing the file with a complete temporary file instead of editing the mapping in place.
- **Publishing while a mapping is open:** If ordinary handles to the target are closed, write and close a temporary file on the same mount, then replace the target with `MoveFileExW` (`MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH`). This publishes a different file object: new mappings read the new version while existing mappings are unchanged. This is not guaranteed if an ordinary target handle is still open. If replacement fails, resolve the handle conflict rather than falling back to in-place modification.
- **Permissions:** The upper layer must support persistent ACLs, as NTFS does. OverlayFS preserves the owner, group, and DACL. If the lower filesystem supplies no ACL, as with DwarFS, OverlayFS uses the actual upper root security descriptor as the default rather than a NULL DACL. Copy-up preserves permissions and does not modify the lower layer. A no-follow handle can change the DACL of an upper symlink itself. Changing a lower volume-local relative symlink's DACL through the mount stages the link and its EAs and ADS, then publishes it only after the change succeeds. The original link and its target remain unchanged. This first copy-up does not support changing owner or group, re-enabling inheritance, or copying up other kinds of lower reparse points through this operation. The operation fails if the mounting process cannot read the lower security descriptor; it does not enable backup privileges or substitute a permissive descriptor. Use OverlayFS locally for one user, not as a security boundary between users.

## Requirements

- Windows x64 with [WinFsp](https://winfsp.dev) installed. CI uses WinFsp v2.2 (2.2.26323). DwarFS is an optional lower filesystem; CI uses DwarFS v0.15.10.
- Building from source requires the Visual Studio C/C++ toolchain and the WinFsp SDK. Once the WinFsp driver is installed, a standard user with the appropriate directory permissions can run OverlayFS.

## Build

Run in **MSVC Developer PowerShell**:

```powershell
./scripts/build.ps1
```

Production source is under `src/`. `src/ovlfs.c` is the single compilation entry point and includes implementation fragments for directory lookup, copy-up, whiteouts, file operations, and reparse points. These fragments are not compiled separately.

## Usage

Download `ovlfs-<tag>.exe` from [Releases](https://github.com/TRSSo/WinFsp-OverlayFS/releases) or use the locally built `ovlfs.exe`. You can put the program in the WinFsp installation's `bin` directory so that it can load the matching WinFsp DLL. The examples call it `ovlfs.exe`. Run `ovlfs.exe -h` to print its build version and options.

```cmd
ovlfs -u <upper> -l <lower> [-m <mountpoint>] [options]
```

```cmd
ovlfs -u C:\upper -l C:\lower -m O:
```

Integrations can pass a live WinFsp device volume root (for example, `\\?\GLOBALROOT\Device\Volume{GUID}\`) as `-u` or `-l`. Keep the trailing backslash and use the path only while that volume is running. OverlayFS does not assign a drive letter to the backing volume or change its permission checks.

### Using DwarFS as the lower layer

DwarFS on Windows is case-sensitive by default, and users lack write permissions. Use the [DwarFS mount option](https://github.com/mhx/dwarfs/blob/main/doc/dwarfs.md#options) `-o case_insensitive,uid=-1,gid=-1` when using it as a lower layer, so children remain accessible after a case-only directory rename; it also allows for writing to existing files when used in conjunction with OverlayFS. No directory in the image should contain two entries whose names differ only in case.

Create a writable `C:\upper` and make sure `C:\dwarfs-lower` does not already exist. Mount the image in one terminal:

```cmd
dwarfs.exe app.dwarfs C:\dwarfs-lower -o case_insensitive,uid=-1,gid=-1
```

Leave it running and mount OverlayFS in another terminal:

```cmd
ovlfs.exe -u C:\upper -l C:\dwarfs-lower -m O:
```

For reads through deep DwarFS paths, try `--batch-lower-parents`. It is off by default and does not detect the lower filesystem type. It attempts batched checks only with at least three parent directories and falls back to individual checks when the fast path does not apply.

For an upper layer on MemFS with frequent writes through at least three upper parents, try `--batch-upper-parents`. It is off by default and does not detect the upper filesystem type. It reopens the upper root for every batch, without caching the handle. The fast path requires ordinary directories throughout the parent chain. Links, missing paths, permission errors, and unsupported queries fall back to individual checks.

### Command-line options

| Option | Description | Default |
|---|---|---|
| `-u <directory>` | **Required.** Local directory for the writable upper layer. | None |
| `-l <directory>` | **Required.** Local directory for the read-only lower layer. The roots must be distinct and neither can contain the other. | None |
| `-m <mountpoint>` | Drive letter (e.g. `O:`) or directory (e.g. `C:\mnt`). | Automatic |
| `-i <milliseconds>` | Kernel metadata cache timeout. | `1000` |
| `-h` | Print the version and usage, then exit. | N/A |
| `--batch-lower-parents` | Batch lower parent-directory checks on deep paths. | Off |
| `--batch-upper-parents` | Batch upper parent-directory checks on deep paths. | Off |
| `--posix` | Enable supported POSIX deletion and rename operations. | Off |
| `-t <threads>` | WinFsp dispatcher threads; zero selects automatically. | `0` |
| `-d <level>` | Debug logging level. | Off |
| `-D <file>` | Debug log destination; use `-` for standard error. | None |

`-i`, `-t`, and `-d` accept decimal integers from 0 through 4294967295. `-i -1` selects infinite caching and `-d -1` selects all debug logs. Other negative, out-of-range, or nonnumeric values prevent mounting.

For paths that start with `-`, use an explicit relative path such as `.\-folder` or an absolute path. `-D -` still logs to standard error.

## Build and test automation

The [Windows workflow](.github/workflows/build.yml) runs on pull requests, pushes to `main`, tag pushes, and manual dispatch. Ordinary branches are tested through their PR; branches without a PR can be run manually in Actions.

The workflow verifies the WinFsp and DwarFS downloads, builds OverlayFS, checks its version and CLI usage, and runs NTFS → NTFS, DwarFS → NTFS, and DwarFS → MemFS on directory and `O:` mounts. Each combination runs the applicable official WinFsp tests and project regressions. The test scripts document known warnings, drive-letter-only cases, and exclusions. The Actions summary groups results by backend and mount phase and separates known warnings from unexpected failures. Tag pushes run the same tests before uploading `ovlfs-<tag>.exe` to the corresponding GitHub Release.

To build locally in MSVC Developer PowerShell, use `./scripts/build.ps1 -OutputPath .\ovlfs.exe`. Add `-ProbePath` to build the test probe. CI uses `scripts/windows-ci.ps1` to install dependencies, build, and run the matrix. The `test/overlay/` scripts group tests by directory merging, copy-up, metadata and write-through, streams, links, rename, and sparsity. The POSIX and official WinFsp suites remain separate.

Regular Windows CI also saves and reopens documents with unmodified portable Notepad++ using both NTFS and MemFS uppers. Remounting OverlayFS over the same MemFS process preserves documents and settings. Restarting MemFS at the same mount path restores the image versions. Launch timings and CSV output are only collected when benchmarking is enabled.

Native test sources are in `test/native/`, with `copy-up-probe.c` dispatching the cases from a single executable. Native benchmark sources are in `test/benchmark/native/`.

### Benchmarks

To run all diagnostics, manually dispatch the Windows workflow with `benchmark` enabled. Set `benchmark_baseline` to a full commit SHA to choose the comparison baseline. Ordinary `perf/windows-*` PR branches automatically run the core benchmarks against the PR base. These prefixes select a narrower benchmark:

- `perf/windows-copy-up-*`: writable opens and copy-up.
- `perf/windows-small-io-*`: 4 KiB reads and writes.
- `perf/windows-large-directory-*`: large directory enumeration.
- `perf/windows-directory-entry-init-*`: directory entry initialization.
- `perf/windows-directory-names-*`: directory name sets.
- `perf/windows-dwarfs-directory-hash-*`: DwarFS directory hashing.

Use `perf/windows-full-*` or manually enable `benchmark` for all diagnostics, including parent lookup, directory buffer and copy buffer sweeps, and Notepad++ callback tracing. All benchmark modes retain the full Windows functional regression suite.

The copy-up benchmark measures read-only opens, read/write open-and-close without modification, timestamp-only changes, and truncating overwrites on the three backend combinations. Each group touches five regular files for the first time and counts bytes successfully written to staging rather than inferring copy volume from the final file size.

The core benchmark alternates between the baseline, current build, and direct DwarFS on the same runner. Read workloads include warm starts, batches of small opens, deep-path hits and misses, directory enumeration, and sequential reads. First-write copy-up uses separate files and compares only the two OverlayFS builds. It does not measure durable flushes or use read-only DwarFS as a write control.

The 4 KiB benchmark accesses random offsets with one outstanding request, with and without `SYNCHRONIZE` access. Reads use lower files and writes use pre-created upper files to exclude first-write copy-up. It measures client P50/P95, event creation and close, completion waits, and native and fallback metadata queries after writes. Backing caches still apply, so this is not a cold-disk throughput test.

The large-directory benchmark uses 100,000 entries across direct NTFS and DwarFS controls, upper-only and lower-only directories, and two merged layouts. Merged layouts include 6,250 case-variant shadows and 6,250 upper-only entries. Each OverlayFS sample uses a new mount process. The benchmark records time to first visible result, full enumeration time, and the increase in the process's peak working set. Backing caches can be reused, and the working-set change is not the isolated size of the deduplication table.

The `windows-mount-benchmark` artifact contains timings for each round and separate diagnostic counters. Logs show medians and ranges. Diagnostic timings include nested calls and cannot be added together. Shared-runner data is for relative comparison on the same machine, not fixed timing thresholds.
