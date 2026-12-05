# Independent integrity audit of SavanXP master

**Snapshot** — 2026-11-28, local `master`, commit `788eabad0af9dc3dbdb9df72e40e94e8d50a5b06`. The cached `origin/master` pointed to the same commit. The working tree was clean at the start. The only repository deliverable is this report. Source, registered tests and the existing project disk image were preserved. The investigation used disposable images and builds outside the checkout. Repository policy requires English for project documentation.

**Assessment** — The strongest evidence concerns file preservation and verification. Three host reproductions using the project's copying code lost data: copying a file onto an alias of itself, moving a changing directory, and moving a directory following a failed enumeration. Three negative controls showed that verification can report success after the condition it is supposed to detect. A separate host probe demonstrated silent corruption of a candidate sparse copy following an I/O error. The cp failure was independently reproduced inside SavanXP. The other two copy-engine losses were reproduced on a host with controlled filesystem conditions. There is no evidence in the reviewed history that anyone intended data loss, concealed a compromise or deliberately sabotaged the project.

**How to read the evidence** — High means user data is at risk or a primary safeguard can affirm that lost data survived. Medium means an advertised behavior or verification path is materially unreliable, or a safety check accepts an invalid state. Low means a bounded limitation or documentation/architecture drift. Source links pin the audited revision, and commit links give the recorded author date. A host reproduction executes project code outside the guest. A controlled fault or stub is identified where used. A static finding establishes what a branch does, without claiming an incident in a live installation. Source references are relative to the snapshot above. Run `git show <commit>:<path> | nl -ba` to reproduce line references and `git show <short-hash>` for the introducing change and its stated purpose. The history establishes provenance more reliably than individual intent.

**Findings** — 6 high, 15 medium and 7 low. Prioritize endpoint identity and safe source deletion (H1, H2, H6), then image-copy error handling, exclusive updates and independent verification of persistence (H3–H5). No fix was applied during this audit.

## Remediation of H1, H2 and H6

The original findings below refer to the audited snapshot. Commit `7098d3d7` on local master contains the subsequent repair.

| Finding | Change in the repair commit | Regression evidence |
| --- | --- | --- |
| H1 | `subsystems/posix/userland/file_copy.c:265` checks endpoint and ancestor identities. Line 443 opens both endpoints and compares their identities before truncating an existing destination. POSIX now honors exclusive creation and supplies the same vnode number through stat and fstat. | The real guest cp rejected a /disk alias in the core smoke. The host test at `tests/host/file_copy_error_test.c:93` also created a hard link after preflight and checked that both names retained their byte. |
| H2 | `file_copy_remove_step` at `subsystems/posix/userland/file_copy.c:643` processes only entries recorded during copying. Conditional writes and deletion at `kernel/native_dispatch.cpp:516` and line 530 check revisions under the kernel lock. Each copied file is flushed before removal begins. | Files exercised a cross-volume move with a new source child, a same-size source edit, a replacement source and a same-size destination edit. It checked the bytes on both sides at each conflict. See `subsystems/posix/userland/filesapp.c:3346`. Cache eviction can expire a revision and stop a move with remaining originals in place. |
| H6 | Both directory readers propagate VFS enumeration errors. The shared engine distinguishes an incomplete listing from EOF in both walks. A recursive cp can continue with readable siblings. A move with a failed listing cannot enter source removal. | Six host cases injected EIO during root or nested enumeration. They checked contents, failures and the absence of source removal. Only the initial rename and directory read are intercepted. Revisions are stubbed on the host and exercised on the guest. |

The repair also prevents a non-truncating write open on an oversized memory-backed rescue file from discarding its tail. The open reports the storage capacity error before changing the file.

### Verification record

- `./build.sh smoke native-test` exercised conditional writes, rejection of stale and aliased witnesses, and successful conditional deletion. The guest recorded `init: NATIVE TEST runner exited with 0` and `NATIVE TEST PASS`.
- `sxgui-smoke` passed its visual Notepad scenario with eight screenshots. `sxfs-smoke` and `partition-smoke` each ran one host test and passed.
- `./build.sh build` completed after the reboot with 14 build steps, zero warnings and `check_shared_libs: OK`.
- `./build.sh test` passed 85 of 89 registered tests. The Windows XP text reference and three Alpine musl/Xlib or transport fixtures were unavailable. The first restricted run had seven LeakSanitizer failures and two socket failures. The rerun had zero failures. The extended `file-copy-error-test` also passed independently under CTest and with `-Wall -Wextra -Werror`.
- `./build.sh smoke smoke` produced `SMOKE PASS` and the guest runner exited 0. It logged the rejection of the aliased copy and validated the original file. An initial post-reboot Files launch stopped during staging while CTest was configuring the same build tree. The sequential `./build.sh smoke filesapp-smoke` rerun recorded `FILESAPP SMOKE copy checks done, 0 failed` and guest exit 0, matching the recovered pre-reboot serial result.
- `./tools/verify_doom_persistence.sh --jobs 4` printed `Doom persistence: PASS` using an isolated image and the synthetic WAD. An independent extraction of the final image into a new directory matched all five pre-build SHA-256 digests. The executable digest was `9ff6655e2f05346cc5bd35af7c63bda04c45de0a0b7cbd6404fd46a5972c90aa` and the WAD digest was `3c46b55728f0b043fcff3e24f42f22a629c25d1e3eb4cc61cfb88070b4907c99`.

## Remediation of H3–H5 and same-volume moves

| Finding | Repair and regression check |
| --- | --- |
| H3 | `5ead7350` hashes five installed Doom files before the build and compares them against a fresh extraction afterward. On a disposable image, deleting the executable produced an exit status of 0 with the old verifier and 1 with the new verifier. Deleting the WAD also produced 1 with the new verifier. The full rebuild with the shareware `doom1.wad` matched all five hashes. |
| H4 | `d909209e` propagates extent query errors and premature EOF. It copies normally when extent queries are unsupported and publishes the recovery image only after copying succeeds. `prepare-disk-test` injects both errors and checks that the source stays intact and no incomplete recovery image remains. |
| H5 | `d909209e` makes `update-disk --image` acquire the shared sidecar lock before opening the image for writing. `prepare-disk-test` checks that another handle cannot acquire that lock during the update and can acquire it afterward. |
| Same-volume move | The copy engine's preflight used to be followed by a replacing rename. The engine now requests an atomic no-replace rename for a move without merge. `file-copy-error-test` creates the destination after preflight and checks that the conflict leaves both files intact. The SUN and POSIX guest tests exercise the kernel operation. |

## High severity

### H1. POSIX cp can empty the source and return success

- **Locations and contract.** [subsystems/posix/userland/coreutils/cp.c:23–47](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/coreutils/cp.c#L23-L47), [70–88](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/coreutils/cp.c#L70-L88) and [subsystems/posix/userland/file_copy.c:198–211](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L198-L211), [335–347](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L335-L347). The guard is intended to prevent copying a file onto itself. The Files copy rules are described in [docs/desktop/FILES.md:164–171](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/desktop/FILES.md#L164-L171), [194–199](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/desktop/FILES.md#L194-L199).
- **Origin and interpretation.** [f26a5cbe](https://github.com/SavanDev/SavanXP/commit/f26a5cbe79f9446f1c4c4449a7042ee7709a5c8e) (2026-10-21) introduced the native-tree POSIX coreutils replacement with a truncating destination open. [338bb7a0](https://github.com/SavanDev/SavanXP/commit/338bb7a0f054564a825876a3ee8fad2f0f261dcf) (2026-11-14) introduced the shared engine and a self/descendant check. The comparison is lexical. An incomplete safeguard is consistent with the change history.
- **Evidence.** Built the actual cp, coreutils helper and file_copy sources with the host C compiler. In a disposable directory containing a six-byte file, `sx-cp item ./item` exited 0 and `wc -c item` returned 0. The two arguments open the same file. The destination open truncates the already-open source before the first read. Independently reproduced inside QEMU by an SDK-built diagnostic that spawned the installed /bin/cp on /audit-cp and /./audit-cp. The guest recorded `launched=1 status=0 before=6 after=0`.
- **Impact and resolution.** A spelling difference can destroy an existing file without an error. Before a destructive open, compare stable identities for both endpoints. Check directory ancestry using resolved filesystem identities as well. Test equivalent paths, mount aliases where supported, a genuine separate destination, and preservation of the original bytes on rejection.

### H2. A cross-volume Files move can delete a newly arrived source file

- **Locations and contract.** [subsystems/posix/userland/file_copy.c:227–242](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L227-L242), [440–447](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L440-L447), [474–495](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L474-L495), [502–533](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L502-L533), [subsystems/posix/userland/filesapp.c:2543–2546](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/filesapp.c#L2543-L2546), and [docs/desktop/FILES.md:164–169](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/desktop/FILES.md#L164-L169). The documented order is copy first, then remove the source after success.
- **Origin and interpretation.** [338bb7a0](https://github.com/SavanDev/SavanXP/commit/338bb7a0f054564a825876a3ee8fad2f0f261dcf) (2026-11-14) added incremental tree copying and a second source-tree traversal for deletion. This lets the GUI report progress. The membership of the two traversals can differ.
- **Evidence.** A host harness linked the actual engine and forced only the initial rename to report EXDEV. It created a new regular source file named late when the job entered FILE_COPY_REMOVING. The engine returned success. The originally copied entry existed at the destination. The late entry existed at neither endpoint. The reproduction used disposable directories.
- **Impact and resolution.** Another process writing to a directory while the user moves it can lose its file. Restrict removal to the entries proved copied, recheck their identities and versions, leave added or changed entries in place, and report a partial move. Add a deterministic test that inserts and replaces entries between the two phases.

### H3. The external application persistence test can pass after the image loses the application

- **Locations and contract.** [tools/verify_doom_persistence.sh:117–134](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/verify_doom_persistence.sh#L117-L134), [libsxfs/sxfs_cli.c:425–440](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/libsxfs/sxfs_cli.c#L425-L440), [.github/workflows/ci.yml:48–49](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/.github/workflows/ci.yml#L48-L49), and the persistence rule in [AGENTS.md:152–161](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/AGENTS.md#L152-L161), [276–286](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/AGENTS.md#L276-L286). The verifier records pre- and post-build hashes to protect /bin and /games.
- **Origin and interpretation.** [22d26cdb](https://github.com/SavanDev/SavanXP/commit/22d26cdbed150856b1e0a0459c8f804ebf5428ae) (2026-09-25) introduced the shell verifier during the Linux tooling migration. Both extractions use the same host directory. The extractor writes present files and leaves unrelated pre-existing files in that directory.
- **Evidence.** The normal verifier printed `Doom persistence: PASS` using its synthetic WAD. In a separate negative control, the real sxfs-cli extracted a disposable image containing bin/doomgeneric. After removing that entry from the disposable image, extraction reported zero files. The reused host directory still contained the old file, SHA-256 `239f59ed55e737c77147cf55ad0c1b030b6d7ee748a7426952f9b852d5a935e5`. A fresh extraction had no file. Thus the verifier's comparison accepts stale bytes. The ordinary build was not observed deleting Doom.
- **Impact and resolution.** CI can attest that a missing external binary or WAD survived. Extract into two initially empty directories or hash files directly from each image. Add a negative control that removes a required path from the second image and requires a nonzero exit.

### H4. Sparse image copying can silently substitute zeroes for unread data

- **Locations and contract.** [tools/sxfs_sync.py:225–269](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/sxfs_sync.py#L225-L269), [306–327](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/sxfs_sync.py#L306-L327), [425–432](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/sxfs_sync.py#L425-L432), [468–476](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/sxfs_sync.py#L468-L476) implements copying for image synchronization and recovery. The repository requires preservation of installed binaries and assets.
- **Origin and interpretation.** [12b32699](https://github.com/SavanDev/SavanXP/commit/12b326998f2f46680a64034bf40636a620083acc) (2026-09-26) introduced sparse copying to reduce disk usage and time. The extent loop treats any OSError from seeking the next data extent as completion. A short read can likewise terminate a copy before all expected bytes arrive.
- **Evidence.** Injected EIO into the next-data query of the real copy routine on a six-byte host file. The function returned normally. Input hex `414243444546` became `000000000000` in the resulting candidate. Truncating to the expected file size hides the missing payload. This isolated probe exercised the copier, not an installed system. A damaged header can fail later checks, whereas valid metadata cannot establish payload equality.
- **Impact and resolution.** A staging or recovery copy can have the right length and incorrect contents. Treat only the documented end-of-extents result as completion. Fall back to a dense copy for unsupported sparse operations, propagate real I/O errors, and reject unexpected EOF. Inject errors after an intact header and inside a payload in regression tests.

### H5. The installed-disk updater can modify a regular image while another owner holds its lock

- **Locations and contract.** [tools/update_disk.py:91–119](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/update_disk.py#L91-L119), [tools/run_qemu.py:597–605](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/run_qemu.py#L597-L605), and [tools/sxfs_sync.py:515–556](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/sxfs_sync.py#L515-L556), [665–669](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/sxfs_sync.py#L665-L669). The emulator and synchronization paths coordinate access to a regular image with a sidecar lock. Review also [docs/build/BUILD_CMAKE.md:202–215](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/build/BUILD_CMAKE.md#L202-L215).
- **Origin and interpretation.** [f9b9e810](https://github.com/SavanDev/SavanXP/commit/f9b9e810295a877b957ef03035d293a3a46fc3a4) (2026-11-28) introduced the in-place installed-disk updater. The block-device branch has an exclusive claim. The regular-file branch opens the image read/write with no-follow protection and does not acquire the shared project lock. The distinction between paths explains the omission, but supplies no consistency guarantee for regular images.
- **Evidence.** Held the actual exclusive sidecar lock on a disposable regular image. The real update_image function entered its update routine once while the lock was held. Only the inner mutation routine was replaced by a sentinel. Source inspection shows the updater can take a snapshot and write or restore it while QEMU, the synchronizer, or another updater mutates the same regular image. No live disk was raced in this audit.
- **Impact and resolution.** Writes can be lost, including by a rollback that overwrites another process's newer data. Acquire the same per-image lock for the full regular-file transaction, including validation and rollback. Exercise contention between updaters and against the emulator with disposable images.

### H6. A directory read error can produce a successful partial copy and a destructive move

- **Locations and contract.** [subsystems/posix/userland/file_copy.c:126–141](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L126-L141), [440–460](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L440-L460), [502–533](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L502-L533), [subsystems/posix/sdk/v1/runtime/posix.c:2644–2659](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L2644-L2659), and [subsystems/posix/userland/file_copy.h:14–18](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.h#L14-L18). The runtime sets errno and returns null when the directory read fails. The copying engine treats every null as successful exhaustion.
- **Origin and interpretation.** [338bb7a0](https://github.com/SavanDev/SavanXP/commit/338bb7a0f054564a825876a3ee8fad2f0f261dcf) (2026-11-14) added directory enumeration to the shared copy/move engine. It handles path-length errors but omits the separate directory-read error convention. This affects a stable tree and needs a different correction from H2.
- **Evidence.** A host harness linked the unchanged engine and injected one EIO from readdir after it returned the first of two regular files, only during the copy phase. A plain copy returned 0, reported zero failures and copied one of two files. With the rename forced to EXDEV, the move returned 0, reported zero failures, removed both source files and left one destination file. No writer changed the tree in either case.
- **Impact and resolution.** An ordinary storage or enumeration error can make the sole copy of unvisited files disappear. Clear errno before readdir and propagate a nonzero errno when it returns null. Block source removal on an incomplete traversal. Assert file contents and source retention under injected read errors.

## Medium severity

### M1. The smoke runner can return success after an explicit failure and exit 42

- **Locations and origin.** [tools/run_smoke.py:571–608](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/run_smoke.py#L571-L608), [645–653](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/run_smoke.py#L645-L653). [22d26cdb](https://github.com/SavanDev/SavanXP/commit/22d26cdbed150856b1e0a0459c8f804ebf5428ae) (2026-09-25) introduced the Linux runner with a settling period after matching the success token.
- **Evidence.** Ran the actual runner against a controlled serial producer. It emitted FIXTURE PASS, then FIXTURE FAIL about 700 ms later, then exited 42 during the settling period. The runner returned 0 and reported success. The producer was a test double, not QEMU. This demonstrates runner semantics without attributing such an exit to any guest scenario.
- **Impact and resolution.** A failure emitted after an early success token can disappear from the verdict. Keep monitoring for failure until the scenario's completion boundary. Define acceptable process exits per scenario and distinguish runner-initiated shutdown. Test both token orders, unexpected exits and host-requested termination.

### M2. The installed-disk updater accepts a missing backup GPT header

- **Locations and origin.** [tools/update_disk.py:39–74](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/update_disk.py#L39-L74), [tools/prepare_disk.py:44–53](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/prepare_disk.py#L44-L53), [79–83](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/prepare_disk.py#L79-L83), and [docs/build/BUILD_CMAKE.md:202–215](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/build/BUILD_CMAKE.md#L202-L215). [f9b9e810](https://github.com/SavanDev/SavanXP/commit/f9b9e810295a877b957ef03035d293a3a46fc3a4) (2026-11-28) added the reader as a safety check for updates to an existing installation.
- **Evidence.** In a disposable image with the expected layout and a root signature, the real read_layout returned the same layout, including root_size 4194304, after zeroing the backup GPT header. Reading the backup address from the primary header does not verify the backup. The reader also does not rule out conflicts from additional partition entries. This probe tested layout acceptance, not a complete boot or write to hardware.
- **Impact and resolution.** A damaged or conflicting layout can pass the pre-write check. Validate both headers and their entry arrays, bounds, checksums and overlaps before writing. Fail with a diagnostic that identifies which copy or range is inconsistent. Cover a destroyed backup and a conflicting extra entry.

### M3. Valid Web Viewer favorites can exceed the only write operation used to save them

- **Locations and contract.** [system/webview/favorites.h:10–22](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/system/webview/favorites.h#L10-L22), [system/webview/webview.c:3552–3559](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/system/webview/webview.c#L3552-L3559), [3572–3602](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/system/webview/webview.c#L3572-L3602), [kernel/native_dispatch.cpp:277–285](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/native_dispatch.cpp#L277-L285), [include/abi/savanxp_native_abi.h:584](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/include/abi/savanxp_native_abi.h#L584), [docs/desktop/WEBVIEWER.md:55–71](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/desktop/WEBVIEWER.md#L55-L71), and [tests/host/webview_favorites_test.c:90–101](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tests/host/webview_favorites_test.c#L90-L101).
- **Origin and interpretation.** [3fe10ee8](https://github.com/SavanDev/SavanXP/commit/3fe10ee8222696e5290522ad78d9383ef0b60d1d) (2026-11-27) added persistent favorites. [7b736318](https://github.com/SavanDev/SavanXP/commit/7b7363185707df260583d9348d10250792b760f8) (2026-11-09) had already defined a 4096-byte small-write limit. The mismatch is in the consumer. The kernel limit has its own intended scope.
- **Evidence.** The actual serializer accepted 20 favorites, each with a valid 215-character URL and short title. Serialized length was 4465, exceeding 4096 before the advertised 24 entries. The only save call rejects this length. In-memory state is changed before saving. The UI reports the write failure and the edit is lost on reload. Serialization was executed on the host. The rejection and reload consequence follow from the call chain.
- **Impact and resolution.** The usable capacity depends unexpectedly on URL length. Save the complete allowed set through an appropriate file-writing interface, protect the previous file during replacement, and keep the unsaved state explicit. Test the largest valid set through save and reload.

### M4. The Favorites end-to-end visual check deliberately omits the failing interactions

- **Locations and origin.** [tools/shoot_session.py:3533–3536](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/shoot_session.py#L3533-L3536), [3540–3585](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/shoot_session.py#L3540-L3585) and [docs/desktop/WEBVIEWER.md:73–80](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/desktop/WEBVIEWER.md#L73-L80). [3fe10ee8](https://github.com/SavanDev/SavanXP/commit/3fe10ee8222696e5290522ad78d9383ef0b60d1d) (2026-11-27) introduced the flow. [862ec5b1](https://github.com/SavanDev/SavanXP/commit/862ec5b15b553281ccc979ec3c415068a570d7d4) (2026-11-27) removed the flaky Add/persistence interaction from the active visual path. The change records five failures in ten historical runs and a manual check.
- **Evidence and impact.** The active scenario can succeed without establishing that clicking Add persists a favorite across restart. This is a documented coverage reduction, distinct from M3. The feature itself remains enabled. The historical failure rate was not remeasured during this audit.
- **Resolution.** Expose the omitted interaction as a separately named skipped or failing check, diagnose event delivery and completion synchronization, then restore an end-to-end save and reload assertion.

### M5. Some declared Win32 exports return values indistinguishable from successful implementations

- **Locations and contract.** [subsystems/win32/dlls/kernel32/declared.txt:15–18](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/win32/dlls/kernel32/declared.txt#L15-L18), [subsystems/win32/dlls/msvcrt/declared.txt:23](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/win32/dlls/msvcrt/declared.txt#L23), [subsystems/win32/dlls/declared.py:91–107](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/win32/dlls/declared.py#L91-L107), and the declared-export policy in [docs/userland/WIN32.md:283–302](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/userland/WIN32.md#L283-L302).
- **Origin and interpretation.** [05ace202](https://github.com/SavanDev/SavanXP/commit/05ace2028ba63a310d7edc25121b646d2cfe88d6) (2026-11-21) distinguished load-time import coverage from genuinely implemented exports. This is a justified compatibility mechanism. Incorrect return values obscure the distinction for callers.
- **Evidence and impact.** IsBadReadPtr and related checks declare a constant zero, which reports a successful check even for a nonempty range the stub never examined. The mktime stub returns epoch zero, a valid time, instead of the documented failure value. These findings come from declarations and generator behavior. No Windows application fault or security exploit was tested. [Microsoft pointer API](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-isbadreadptr) · [Microsoft CRT mktime](https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/mktime-mktime32-mktime64?view=msvc-170)
- **Resolution.** Implement the contract or return the documented failure for unsupported cases, taking account of zero-length checks. Add return-semantics tests for the declared exports independently of the loader's import-resolution tests.

### M6. SxGL's completed lighting slice skips spot cutoff for directional lights

- **Locations and contract.** [system/gfx/sxgl.c:3829–3864](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/system/gfx/sxgl.c#L3829-L3864), [tests/host/sxgl_conformance_test.cpp:318–322](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tests/host/sxgl_conformance_test.cpp#L318-L322), [373–384](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tests/host/sxgl_conformance_test.cpp#L373-L384), and [docs/roadmaps/open/SXGL_VERSIONS_ROADMAP.md:3–6](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/roadmaps/open/SXGL_VERSIONS_ROADMAP.md#L3-L6), [159–160](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/roadmaps/open/SXGL_VERSIONS_ROADMAP.md#L159-L160). OpenGL 1.1 specifies independent distance attenuation and spotlight terms in section 2.13.1. [OpenGL 1.1 specification](https://registry.khronos.org/OpenGL/specs/gl/glspec11.pdf#page=54)
- **Origin and interpretation.** [00faf6ec](https://github.com/SavanDev/SavanXP/commit/00faf6eca8302086a487b7d09dba36437ac57c60) (2026-10-29) introduced the earlier lighting subset. [643cbdb9](https://github.com/SavanDev/SavanXP/commit/643cbdb9f588c52dea71b8ec4edfbe6e7267c0d9) (2026-11-27) recorded completion of this lighting slice. The positional-light test did not cover the directional branch. The whole OpenGL roadmap remains open.
- **Evidence.** Linked the original CPU renderer objects and reused the host conformance harness. In a dark scene, a directional light with position w=0, direction +Z, cutoff 30 degrees and white diffuse illumination returned a white center pixel outside the cone, with GL error 0. The expected pixel was black. The implementation evaluates spot cutoff only inside the positional branch.
- **Impact and resolution.** Legal states render incorrectly while the conformance suite passes. Apply the spot term independently of distance attenuation and test inside and outside the cone for both kinds of light.

### M7. POSIX setvbuf reports success while ignoring the requested buffering mode

- **Locations and contract.** [subsystems/posix/sdk/v1/runtime/posix.c:2848–2869](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L2848-L2869), [4045–4060](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L4045-L4060), [5808](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L5808) [subsystems/posix/userland/libctest.c:319–327](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/libctest.c#L319-L327), and [subsystems/posix/sdk/v1/include/stdio.h:46–58](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/include/stdio.h#L46-L58). A successful unbuffered-mode request changes when output becomes visible.
- **Origin and interpretation.** [6bec8d8b](https://github.com/SavanDev/SavanXP/commit/6bec8d8bfed05638f052831235dd81142b8fd2d9) (2026-09-03) treated buffering requests from ports as performance hints. This rationale is recorded. Buffering also changes observable I/O semantics.
- **Evidence and impact.** The function discards the supplied buffer, size and mode and returns success for a usable stream. The small-write path continues accumulating bytes. The test checks the return code and does not observe an independent reader. The independent guest diagnostic requested _IONBF on a newly opened stream, successfully wrote one byte and measured zero bytes from a separate stat. An individual flush made the byte visible. The SDK accepts the mode but does not deliver the requested behavior.
- **Resolution.** Honor supported modes, return failure for a valid request the runtime cannot apply, and test visibility from a separate descriptor before an explicit flush. Configure buffering before the first stream operation in the regression.

### M8. Documented independent build paths cause the shared-library verification step to reject a good build

- **Locations and contract.** [build.sh:7–9](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/build.sh#L7-L9), [553–559](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/build.sh#L553-L559), [tools/check_shared_libs.py:163–176](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/check_shared_libs.py#L163-L176), [218](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/check_shared_libs.py#L218), and [docs/build/BUILD_LINUX.md:33–36](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/build/BUILD_LINUX.md#L33-L36).
- **Origin and interpretation.** [b0c0833e](https://github.com/SavanDev/SavanXP/commit/b0c0833e5148f04c16f1e07ba07e32b7d8fe65e2) (2026-10-19) introduced the tracked library checker in a clean-checkout build fix. The checker infers the staging tree from the CMake directory's parent.
- **Evidence.** A fresh build with SAVANXP_OUTPUT_ROOT ending in out and SAVANXP_BUILD_DIR ending in sibling cmake compiled all 1924 steps, then returned 2 looking for diskfs/lib in the wrong parent. A second fresh build with normal/linux under the output root completed and printed `check_shared_libs: OK`. Each build reported 16 warnings.
- **Impact and resolution.** A documented path choice causes a reproducible false failure. Pass the actual staged directory to the checker or obtain it from the configured build. Keep the error for a genuinely missing library tree and test both directory layouts.

### M9. Two authoritative documents prescribe different APIs for new in-tree applications

- **Locations and origin.** [docs/userland/SYSTEM_LAYERING.md:3–23](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/userland/SYSTEM_LAYERING.md#L3-L23), [53–55](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/userland/SYSTEM_LAYERING.md#L53-L55), [AGENTS.md:115–126](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/AGENTS.md#L115-L126), and [docs/userland/SUN.md:158–168](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/userland/SUN.md#L158-L168). The earlier layering guidance is present in [4f671593](https://github.com/SavanDev/SavanXP/commit/4f6715936828b508e331c2972f06ef3b25616a5b) (2026-10-16). [29520c3c](https://github.com/SavanDev/SavanXP/commit/29520c3cb6135d897509d1c02796784fcd57ecde) (2026-11-05) established the SUN rule. [331c1a4a](https://github.com/SavanDev/SavanXP/commit/331c1a4a1e003caf39b1541af0be28bdac7fedbc) (2026-11-26) is an example of the SUN transition.
- **Evidence and impact.** The layering document calls itself the source of truth and directs new ordinary applications to POSIX. The later repository rule directs every new in-tree program to SUN, with missing functionality added alongside its first consumer. Existing POSIX programs and external ports remain supported. Both instructions are still visible to contributors.
- **Resolution.** Bring the layering guide into agreement with the current SUN policy and link to the rules for existing POSIX software, external ports and migrations. This is documentation drift, not evidence of a covert API restriction.

### M10. The Files guest test fails on a supported build without FFmpeg

- **Locations and contract.** [system/shell/file_assoc.c:536–568](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/system/shell/file_assoc.c#L536-L568), [tools/smoke_catalog.py:518–523](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/smoke_catalog.py#L518-L523), [CMakeLists.txt:503–519](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/CMakeLists.txt#L503-L519), [cmake/UserPrograms.cmake:582–590](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/cmake/UserPrograms.cmake#L582-L590), and [docs/media/MEDIA_PLAYER.md:14–30](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/media/MEDIA_PLAYER.md#L14-L30).
- **Origin and interpretation.** [467bfa7b](https://github.com/SavanDev/SavanXP/commit/467bfa7b09c09ddb4f133c36f364059c5f9b6111) (2026-10-04) introduced assertions for an unconditional launcher. Later on the same date, [ada896f8](https://github.com/SavanDev/SavanXP/commit/ada896f817f55947f4633ded44a6aefb5ce6081b) (2026-10-04) made the player conditional on a real FFmpeg build, with explicit reasons. [f3c373af](https://github.com/SavanDev/SavanXP/commit/f3c373afbeeb46c4c64fa915674769afe6abc5ca) (2026-11-26) carried the older assertions forward during the shell refactor. The supported no-port build omits the player by design.
- **Evidence and impact.** A fresh successful build without the optional FFmpeg port omitted /bin/mediaplayer. Real QEMU filesapp-smoke exited 1 after logging ten other associations and `FILESAPP SMOKE FAIL scan: the launcher takes .mp3`. The scenario also unconditionally expects AVI and FLAC. This is a false failure of the association test and blocks the subsequent checks in this configuration.
- **Resolution.** Express the configured build profile in the expectation. Require present player metadata and all three associations in the FFmpeg-enabled profile, and require absence of a stale media handler in the base profile. Removing the assertions would lose useful coverage.

### M11. A failed EFI restore deletes the saved EFI image

- **Locations and contract.** [tools/update_disk.py:77–88](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/update_disk.py#L77-L88), [91–107](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/update_disk.py#L91-L107), [tools/sxfs_sync.py:543–564](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/sxfs_sync.py#L543-L564), and [docs/build/BUILD_CMAKE.md:208–219](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/build/BUILD_CMAKE.md#L208-L219). The update promises restoration of the old EFI system partition if its write fails. The possibility of an interrupted update with a newer root is separately documented.
- **Origin and interpretation.** [f9b9e810](https://github.com/SavanDev/SavanXP/commit/f9b9e810295a877b957ef03035d293a3a46fc3a4) (2026-11-28) added EFI restoration to update-disk. Its backup lives in a TemporaryDirectory whose cleanup also runs when the restore raises an exception. The SxFS block writer already has a retain-on-restore-failure path.
- **Evidence and impact.** Exercised the real update and write_esp control flow with an in-memory device adapter, a successful simulated root update and independent errors on both EFI writes. The first write used new bytes, the restore received the original bytes, the exception escaped and esp-before.img no longer existed. No physical device was touched. A subsequent restore cannot use the saved image, and the user receives the second I/O error without the mixed-version recovery diagnostic.
- **Resolution.** Retain a flushed backup in the recovery directory if restoration fails. Record both errors, the committed root state and the backup path. Test a failed restore separately from a failed first write and from a failure while capturing the old EFI partition.

### M12. A fresh full Linux reference profile cannot be reconstructed from the tested mirrors

- **Locations and contract.** [subsystems/linux/profile/alpine.lock:23](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/profile/alpine.lock#L23), [subsystems/linux/profile/profile.sh:29–32](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/profile/profile.sh#L29-L32), [54–82](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/profile/profile.sh#L54-L82), and [docs/userland/LINUX.md:253–266](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/userland/LINUX.md#L253-L266). The project pins file names, versions and SHA-256 values so guest results can be compared with a known Linux environment.
- **Origin and interpretation.** [b1ed998d](https://github.com/SavanDev/SavanXP/commit/b1ed998d67ff02f66d8cfa104990148c1dcbeda9) (2026-11-14) froze the Alpine profile for the Xeyes reference. The pin is appropriate. External package availability is an additional dependency, and the historical availability at the time of the commit was not retested.
- **Evidence and impact.** On 2026-11-28 the setup downloaded the pinned root archive and the preceding packages, then failed. Direct HTTPS requests for v3.24/main/x86_64/libffi-3.5.2-r1.apk returned HTTP 404 at both dl-cdn.alpinelinux.org and dl-2.alpinelinux.org. The pinned musl-dev package remained available separately. This prevents full stock-profile setup from these mirrors on that date. Availability at every possible archive is unknown.
- **Resolution.** Supply a durable, hash-verified archive for the published profile, or publish and verify a new version of the profile and its expected outputs. Preserve the ability to run the old one from an archived package cache.

### M13. The POSIX SDK rejects the standard flush-all operation

- **Locations and contract.** [subsystems/posix/sdk/v1/runtime/posix.c:3444–3450](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L3444-L3450), [5567–5573](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L5567-L5573) and [subsystems/posix/sdk/v1/include/stdio.h:50–60](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/include/stdio.h#L50-L60). Passing a null stream to fflush requests flushing of all applicable open streams. [WG14 C working draft, section 7.23.5.2](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3220.pdf)
- **Origin and interpretation.** [9188aef3](https://github.com/SavanDev/SavanXP/commit/9188aef33866c7e06e9946783f445cb2df2de989) (2026-03-13) introduced buffered output for the Doom port and returned EOF on a null stream. [4292bbc0](https://github.com/SavanDev/SavanXP/commit/4292bbc0ad0b6dadeabe8d68330a7d2f85a53594) (2026-10-22) added locking and the explicit invalid-argument error. History explains the single-stream implementation. No project specification found grants fflush(NULL) a different meaning.
- **Evidence and impact.** In QEMU the SDK diagnostic wrote one byte to each of two streams. fflush(NULL) returned -1 with errno 22. Both files remained zero bytes long. Flushing the two streams individually succeeded and made both bytes visible. Batch flushes requested by ported programs do not occur.
- **Resolution.** Under the existing stream lock, flush every eligible live output stream. Attempt the others if one fails, and return the documented error. Cover two writable streams, a reader, and one failing output.

### M14. Closing a standard stream reports success while its descriptor stays open

- **Locations and contract.** [subsystems/posix/sdk/v1/runtime/posix.c:3290–3304](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L3290-L3304), [5519–5525](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L5519-L5525) and [subsystems/posix/sdk/v1/include/stdio.h:50–60](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/include/stdio.h#L50-L60). A successful fclose closes the associated file. [WG14 C working draft, section 7.23.5.1](https://www.open-std.org/jtc1/sc22/wg14/www/docs/n3220.pdf)
- **Origin and interpretation.** [9440bd13](https://github.com/SavanDev/SavanXP/commit/9440bd139cc0df29b662a91268578ac87080f6c6) (2026-03-11) introduced the standard-stream exception with the first POSIX SDK. Preserving the storage for statically allocated FILE objects is reasonable. The code also bypasses the close of their descriptors. No rationale for that additional behavior was found.
- **Evidence and impact.** In QEMU the diagnostic called fclose(stderr), received 0, then called write on descriptor 2. All 16 requested bytes reached the serial output. There was no intervening open or descriptor reuse. A caller expecting the pipe or redirected file to be closed can keep an unintended writer alive.
- **Resolution.** Disassociate and close standard streams through the normal close path while preserving their static storage. Test descriptor state and pipe EOF after close.

### M15. The ISO preservation check can certify an empty volume when Python optimization is enabled

- **Locations and origin.** [tests/host/iso_volume_test.py:53–76](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tests/host/iso_volume_test.py#L53-L76) and [CMakeLists.txt:1563–1567](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/CMakeLists.txt#L1563-L1567). [75959fb6](https://github.com/SavanDev/SavanXP/commit/75959fb6491aec60db6959e9f0bff09862f5b8b8) (2026-11-09) added ownership and content regression coverage after an ISO permissions fix. All the verdicts for size, ownership, contents and source preservation are ordinary Python assert statements.
- **Evidence.** Ran the unchanged test twice against the real sxfs-cli and a deliberately broken temporary staging tool which created an empty, correctly sized SxFS volume for each request. In normal Python, the test returned 1 and reported changed ownership or permissions. With only PYTHONOPTIMIZE=1 applied to that experiment, it returned 0 and printed `ISO volume contents and ownership: PASS`. The normal suite in this audit used no optimization override.
- **Impact and resolution.** A build environment inherited from a caller can silently remove the checks while the test still runs and reports full success. Use explicit test failures or reject execution with assertions disabled. Retain the empty-volume negative control. Other scripts also use assert, including [tests/host/linux_transport_test.py:30–46](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tests/host/linux_transport_test.py#L30-L46), where receive calls occur inside assert expressions. Their scope needs a separate audit.

## Low severity

### L1. Architecture-neutral kernel sources contain x86-specific spin instructions

- **Locations and contract.** [kernel/rtl8168.cpp:287](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/rtl8168.cpp#L287), [293](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/rtl8168.cpp#L293), [664](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/rtl8168.cpp#L664), [kernel/rtl8139.cpp:385](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/rtl8139.cpp#L385), [kernel/azalia.cpp:78](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/azalia.cpp#L78), [kernel/random.cpp:105](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/random.cpp#L105), and [docs/kernel/ARCH.md:22–48](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/kernel/ARCH.md#L22-L48).
- **Origin and evidence.** The drivers or paths trace to [022f01e0](https://github.com/SavanDev/SavanXP/commit/022f01e0fdfb692006823ab7730fafd66dd8db61) (2026-11-13), [704e7e60](https://github.com/SavanDev/SavanXP/commit/704e7e60f17423ac5d0262b58ee56d9f66782d9d) (2026-11-15), [2ac6c50e](https://github.com/SavanDev/SavanXP/commit/2ac6c50ea9ab9ef40bbda7e2b2e6f1d69065b7fc) (2026-11-07) and [c30bf99d](https://github.com/SavanDev/SavanXP/commit/c30bf99dba04b6ede55a13013dcac1c41367267c) (2026-11-21). Five inline x86 pause instructions bypass arch::cpu_relax. rtl8168.cpp:287 adds a sixth inline assembly site, a compiler barrier. It requires a wrapper with equivalent compiler-ordering semantics. Static source finding. The supported x86 target implements the instruction.
- **Impact and resolution.** A future architecture port must find and replace target-specific details spread through generic code. Use the existing arch::cpu_relax abstraction and check generic translation units for direct architecture instructions as part of portability work.

### L2. The Linux getrandom compatibility table describes obsolete behavior

- **Locations and origin.** [docs/userland/LINUX.md:203](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/userland/LINUX.md#L203), [subsystems/linux/kernel/linux_dispatch.cpp:1124–1153](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/kernel/linux_dispatch.cpp#L1124-L1153), and [docs/kernel/RANDOM.md:62–70](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/kernel/RANDOM.md#L62-L70). [8575f89a](https://github.com/SavanDev/SavanXP/commit/8575f89a02fd06f3c5b2fbdeb9a8705acf476f3e) (2026-11-15) supplied the earlier table entry. [c30bf99d](https://github.com/SavanDev/SavanXP/commit/c30bf99dba04b6ede55a13013dcac1c41367267c) (2026-11-21) changed the implementation and documented the entropy design.
- **Evidence and impact.** The current implementation accepts the recognized nonblocking/random flags and returns EAGAIN before seeding unless the caller permits insecure output. The old row describes the earlier behavior. Consumers using it can handle early-boot failures incorrectly. No evidence indicates that the stronger entropy policy itself exceeds the project's requirements.
- **Resolution.** Update the Linux row to describe the actual flag and unseeded behavior, linking to the entropy document.

### L3. Files gives up naming a duplicate while the next valid name is free

- **Locations and origin.** [subsystems/posix/userland/file_copy.c:573–601](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L573-L601), [subsystems/posix/userland/filesapp.c:2532–2536](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/filesapp.c#L2532-L2536), and [docs/desktop/FILES.md:158–164](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/desktop/FILES.md#L158-L164). [338bb7a0](https://github.com/SavanDev/SavanXP/commit/338bb7a0f054564a825876a3ee8fad2f0f261dcf) (2026-11-14) introduced the naming loop.
- **Evidence and impact.** Ran the real name allocator in a directory containing item, Copy of item and Copy (2) through Copy (99) of item. It returned -1 while Copy (100) of item did not exist. With those names occupied and suffix 100 free, the application cannot create the requested duplicate. No filesystem limitation or documented rationale for this cutoff was found.
- **Resolution.** Search representable suffixes until a free name is found or an actual filesystem limit is hit, propagate lookup errors, and test with the first 99 names occupied.

### L4. Two platform graphics headers still come from the POSIX SDK

- **Locations and history.** [system/gfx/wallpaper.c:3](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/system/gfx/wallpaper.c#L3) from [02d1f7ab](https://github.com/SavanDev/SavanXP/commit/02d1f7ab20e6a23ac7fda0362ae70c2a0e3722e8) (2026-11-19), [system/gfx/mime_icon.c:6](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/system/gfx/mime_icon.c#L6) from [828eba1f](https://github.com/SavanDev/SavanXP/commit/828eba1fd4c176ed2ea52086b84606389480957b) (2026-11-12), and [docs/desktop/PLATFORM_GRAPHICS.md:18–44](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/desktop/PLATFORM_GRAPHICS.md#L18-L44).
- **Evidence and impact.** Ran the documented include check over system/gfx and include/sxgfx. It found exactly those two includes, savanxp/img.h and savanxp/sxe.h. The architecture document explicitly records both exceptions and their purpose. The affected interfaces declare shared image decoding and icon access. The include locations couple neutral code to the POSIX SDK layout. The check supplies no evidence of a forbidden system call.
- **Resolution.** Decide the already recorded question of neutral header ownership. Move the declarations to the neutral layer or explicitly permit those headers, retaining a check for additional cross-layer dependencies. Classified as acknowledged debt.

### L5. Three roadmaps contain 52 source links that do not resolve

- **Locations and history.** [docs/roadmaps/done/SXGFX_ROADMAP.md:151–280](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/roadmaps/done/SXGFX_ROADMAP.md#L151-L280) has 14 affected references, [docs/roadmaps/done/SXGL_ROADMAP.md:35–177](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/roadmaps/done/SXGL_ROADMAP.md#L35-L177) has seven, and [docs/roadmaps/open/SMP_ROADMAP.md:66–598](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/roadmaps/open/SMP_ROADMAP.md#L66-L598) has 31. Examples of the authored paths trace to [02a25bcf](https://github.com/SavanDev/SavanXP/commit/02a25bcf3e3d86e65806c79891c1697782613e33) (2026-10-18) and [ae3e8fed](https://github.com/SavanDev/SavanXP/commit/ae3e8fed1f8a1d48b6ecb78bfebc1c49bf2ba7d9) (2026-10-27). [38d9d4c4](https://github.com/SavanDev/SavanXP/commit/38d9d4c4383b9f8154825439e62d2e417e09f4e6) (2026-11-05) relocated the roadmap files one directory deeper.
- **Evidence and impact.** Checked relative inline Markdown targets against each document's directory. All 52 failed. Removing the trailing colon/line-number notation alone still left every file unresolved. After also going up one directory, all 52 files existed. This checks file existence, not whether each historical line still substantiates its claim. Readers following the links cannot inspect the promised evidence.
- **Resolution.** Repoint references using valid paths and renderer-supported line anchors. Pin a historical revision for historical evidence and use a symbol or current anchor for live specifications. Validate links on future roadmap moves.

### L6. A successful Linux smoke summary can hide five omitted fixture groups

- **Locations and history.** [subsystems/linux/tests/linuxtest.c:253–262](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/tests/linuxtest.c#L253-L262), [591–633](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/tests/linuxtest.c#L591-L633), [subsystems/linux/Linux.cmake:50–64](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/Linux.cmake#L50-L64), [105–118](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/linux/Linux.cmake#L105-L118), [tools/run_smoke.py:645–653](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/tools/run_smoke.py#L645-L653), and [docs/userland/LINUX.md:253–266](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/userland/LINUX.md#L253-L266). [7058af34](https://github.com/SavanDev/SavanXP/commit/7058af3432c835e63722e53f449cfe66ceedbaff) (2026-11-14) added the conditional static musl cases and the serial skip notice. [22d26cdb](https://github.com/SavanDev/SavanXP/commit/22d26cdbed150856b1e0a0459c8f804ebf5428ae) (2026-09-25) is the origin of the serial-verdict runner.
- **Evidence and impact.** On a fresh base image linux-hello exited 0. Its serial log listed args, tls, clock, files and heap as skipped. The normal quiet output printed only success. When the five hash-matched executables were installed with the project's normal execute permissions, the same guest test passed with those cases running. Optional base operation is documented. The coverage distinction disappears in the usual success summary, and guest-side existence checks alone cannot identify a fixture unexpectedly missing from a configured profile.
- **Resolution.** Retain the supported base test and report its skipped count in the summary. Give the full-profile gate an explicit list of mandatory fixture paths and fail it if one expected by that profile is missing.

### L7. Recursive cp rejects a 69-character path on grounds of name length

- **Locations and history.** [subsystems/posix/userland/file_copy.h:24–28](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.h#L24-L28), [subsystems/posix/userland/file_copy.c:82–96](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L82-L96), [405–420](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/userland/file_copy.c#L405-L420), and [subsystems/posix/sdk/v1/runtime/posix.c:73](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L73), [2630–2641](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/subsystems/posix/sdk/v1/runtime/posix.c#L2630-L2641). [338bb7a0](https://github.com/SavanDev/SavanXP/commit/338bb7a0f054564a825876a3ee8fad2f0f261dcf) (2026-11-14) introduced space for 32 active traversal levels. Its comment assumes the 256-byte path limit generally intervenes earlier.
- **Evidence and impact.** Ran the real cp source built for the host with source directories whose names were all one character. A 67-character path with 31 nested directories succeeded. A 69-character path with 32 nested directories failed with “File name too long” and the destination file was absent. The directory pool has 64 slots. Actual descriptor exhaustion was not the cause of the host failure.
- **Resolution.** Treat traversal storage, open descriptors and path length as separate resources. Grow the traversal stack or reopen directories as necessary. If a fixed depth must remain, state it in the user-facing contract and report the actual constraint. Preserve a boundary test with short path components.

## Architecture and security decisions with an explicit rationale

- **Physical NVMe writes.** The default read-only attachment and the nvme-rw override are documented, including the different QEMU boot configuration and the real-device risk. This is an intentional safety boundary. The kernel obtains that decision directly from the boot option. Physical operation was not verified. See [kernel/kernel_main.cpp:405–407](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/kernel/kernel_main.cpp#L405-L407), [boot/limine-dev.conf:29](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/boot/limine-dev.conf#L29) and [docs/kernel/NVME.md:12–24](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/kernel/NVME.md#L12-L24).
- **Elevation and input ownership.** The single-user model reserves raw keyboard and mouse events for the system and exposes user preferences through separate devices. The document gives a concrete reason: a regular application must not read or inject input to an elevation prompt. It also explicitly defers multiple accounts and network identities. See [docs/kernel/USERS_AND_PERMISSIONS.md:229–257](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/kernel/USERS_AND_PERMISSIONS.md#L229-L257), [334–356](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/kernel/USERS_AND_PERMISSIONS.md#L334-L356), [456–465](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/kernel/USERS_AND_PERMISSIONS.md#L456-L465).
- **Browser scripting and IOMMU.** The browser roadmap ties trusted-origin scripting to a later isolation milestone. The IOMMU document marks Intel translation as pending even though detection is implemented. These are declared scope boundaries. See [docs/roadmaps/open/WEBVIEWER_ROADMAP.md:282–306](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/roadmaps/open/WEBVIEWER_ROADMAP.md#L282-L306) and [docs/kernel/IOMMU.md:63–75](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/kernel/IOMMU.md#L63-L75).
- **Kernel object and window budgets.** The limits roadmap distinguishes the removed heap arena ceiling from still-fixed kernel tables. It explains window, descriptor and pipe dependencies and reports headroom. The document does not claim that all limits were removed. See [docs/roadmaps/open/SYSTEM_LIMITS_ROADMAP.md:3–48](https://github.com/SavanDev/SavanXP/blob/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06/docs/roadmaps/open/SYSTEM_LIMITS_ROADMAP.md#L3-L48) and [788eabad](https://github.com/SavanDev/SavanXP/commit/788eabad0af9dc3dbdb9df72e40e94e8d50a5b06) (2026-11-28).

## Audit progress ledger

| Checkpoint | Evidence saved |
| --- | --- |
| Original baseline | Captured the master revision and clean status, both build layouts, 88 host-test outcomes, persistence verifier, initial ten guest scenarios and targeted host probes. |
| Report recovered in the checkout | Copied the original report from the parent directory and checked it byte-for-byte before adding evidence. The copy in the checkout is the continuing record. |
| Files and image safety | Confirmed H6 by injecting one directory read error. Confirmed H5 reached the update routine under an already-held lock. Confirmed M11 removes the saved EFI image after a failed restore. |
| Guest cross-check | The unchanged guest cp returned success and emptied a six-byte source. Guest measurements also confirmed the buffering, flush-all and standard-stream close behaviors in M7/M13/M14. |
| Linux coverage restored in part | Built the pinned static musl fixtures and verified their hashes. linux-hello and linux-restart passed in QEMU with the normal execute permissions. The standalone Linux transport reference subsequently printed LINUX TRANSPORT PASS using its separately hash-matched binary. Full X11 and Win32 reference assets are still outstanding. |
| Extended guest checks | dltest, sonametest, sonametest-newer, ldfailtest, diamondtest, iommu-amd-on, iommu-intel, native-network, power-smoke and taskbar-smoke returned 0. pthread-test, usb-hotplug-smoke, sxbasic-smoke and elevation-smoke also returned 0. The taskbar scenario checked 12 screenshots. |
| ISO verifier negative control | The unchanged test rejected an empty volume under normal Python and accepted the identical empty output with PYTHONOPTIMIZE=1. Added M15 with both return codes and messages. |
| Reproduction appendix | Executed the published C, shell and Python controls in a fresh temporary directory. H1–H6 reproduced with the values printed in the appendix. |

## Verification performed and coverage boundaries

| Area | Work performed | Result or limitation |
| --- | --- | --- |
| Baseline and history | Checked branch, tracked status, repository instructions, subsystem instructions, documentation index, roadmap inventory, relevant commit messages, blame and diffs | 1023 commits reachable from the audited snapshot. The repository contains 3067 tracked files, including 1028 under vendor. 23 open and six completed roadmap Markdown files were inventoried. Inventory does not imply semantic verification of every milestone. |
| Build and SDK tooling | Two fresh isolated Debug builds, different supported path layouts | Normal layout succeeded. Independently located paths failed after compilation as described in M8. |
| Host tests | Ran ./build.sh test against freshly built artifacts. Reran outside the restricted sandbox after sanitizer and local-socket environment failures | 88 registered, 80 passed, eight skipped. No assertions or sanitizers were disabled in the successful run. |
| Mandatory persistence safeguard | Ran tools/verify_doom_persistence.sh on an isolated synthetic-WAD image, then challenged extraction independently with a deleted entry | Ordinary verifier passed. Negative control demonstrates H3. No real IWAD was used. |
| Guest execution | Booted QEMU with TCG and two virtual CPUs. Checked the actual per-scenario exit status and serial output | Core smoke, native-test, linux-hello, win32-hello, win32-window, win32-dialog, windowd-smoke and sxgui-smoke returned 0. The visual sxgui check reported eight screenshots. linux-restart initially returned 1 before reboot with the files fixture missing. filesapp-smoke returned 1 on the optional-media expectation in M10. No KVM device was available. |
| Extended guest coverage | Ran dltest, sonametest, sonametest-newer, ldfailtest, diamondtest, iommu-amd-on, iommu-intel, native-network, power-smoke, taskbar-smoke, pthread-test, usb-hotplug-smoke, sxbasic-smoke and elevation-smoke on the disposable image | All fourteen returned 0. Across all 24 distinct official guest scenarios, 23 eventually passed and filesapp-smoke failed as described in M10. The custom guest diagnostic is counted separately. |
| Linux compatibility profile | Ran isolated installation of the pinned Alpine profile, including a retry with network access | Root archive and a subset of packages downloaded. The configured CDN returned HTTP 404 for libffi-3.5.2-r1.apk. Full-profile validation remains incomplete. Independently fetched the pinned musl-dev APK (SHA-256 310b51cff12e1d5ce5f135c558a82e2550427da5465bbd16c9ff9b05e63ee3d9), compiled args/tls/clock/files/heap with the project flags, and matched all five hashes to profile/expected/fixtures.sha256. An intermediate manual install omitted the execute mode and correctly failed with permission denied. With mode 100755 as supplied by the normal packager, linux-hello ran all five, and linux-restart passed files-write, machine reset, files-check and files-remove. |
| Host negative controls | Exercised cp, incremental move, SxFS extraction, sparse copying, GPT validation, Web Viewer serializer, SxGL CPU rasterizer and smoke runner | Evidence and boundaries are attached to H1–H6, M1–M3, M6, M11 and L3. Temporary files, faults and test doubles were confined to the audit directory. |
| Desktop, graphics and subsystem contracts | Compared Files copy/move rules, favorites storage and visual checks, OpenGL lighting roadmap, Win32 stub manifests, POSIX stdio and Linux randomness with implementation and history | Findings above. No live Windows XP proprietary fixture or physical graphics device was used. |
| Architecture and security controls | Compared selected architecture rules, SUN/POSIX layering, device update safeguards, entropy rules and roadmap gates | The review supports specific drift and fail-open paths, not a general conclusion that the security architecture is excessive. |

The eight skipped host tests were win32-pe-fixtures-test, win32-cards-test, win32-solitaire-test, win32-wordpad-test, win32-text-xp-test, linux-x11-xlib-test, linux-transport-reference-test and linux-x11-xeyes-test. Their required reference assets or profile were unavailable to that build. After that run, the unchanged linux-transport-reference-test passed separately on Linux with the pinned transport binary (SHA-256 5915b24a2fe1e59937f51e24c93f3f7d05e468f56cd1aeaffb8a37be25962a7e). The host suite totals above retain the original CTest result. A passing base scenario cannot substitute for them.

## Roadmap claims checked against this snapshot

| Roadmaps | Scope independently checked | Evidence still outstanding |
| --- | --- | --- |
| Completed SDK v2 and Threads | Built a separate POSIX diagnostic against the staged 2.0 SDK and ran it in the guest. All five loader scenarios passed. pthread-test passed with two emulated CPUs. | External toolchain and consumer matrix, thread lifetime and scheduler stress. Successful SDK linkage does not imply the stdio semantics in M7/M13/M14. |
| Completed USB and SxBASIC | usb-hotplug-smoke and sxbasic-smoke passed. USB's status distinguishes emulated phases from a historical test on a development machine. | Independent hardware reproduction, other USB controllers and devices, the BASIC IDE's full interactive and executable-generation workflows. |
| Completed SxGFX and SxGL, open SxGL Versions and Virgl | Real windowd and sxgui guest tests, the host rasterizer/conformance suite and an independent lighting control. M6 concerns a later lighting completion claim. L5 concerns navigability of older evidence. | Full state and pixel conformance, Virgl GPU path, performance and hardware parity. |
| Linux Subsystem, Win32 Subsystem and Win32 WordPad | Linux base and five musl groups, a restart and the transport host reference. Three base Win32 guest scenarios and manifest/return-value review. | Full Alpine userspace and X11 reference profile, proprietary WordPad/XP reference suite, and stage-by-stage behavioral parity. |
| SxFS, VFS, FAT and Removable Media | Host filesystem tests, real SxFS extraction, fault-injected copy controls, update layout reader, the power and Linux restart scenarios. | Power loss at each write phase, FAT interoperability, migration/reclamation, removable optical support and physical media. |
| SMP, Portability, Drivers, Driver Framework and System Limits | Two-CPU TCG, IOMMU AMD enabled and Intel inventory scenarios, kernel arch boundary and declared budget checks. | Long-running contention, DMA on physical systems, all driver lifecycle stages, i386 and another architecture. |
| Web Viewer, Image Viewer and Timezone | Favorites, web roadmap status chronology, GUI/association smoke and registered host tests. The 2026-11-09 table mentioning pending HTTPS is explicitly historical. | Browser layout/download/TLS acceptance matrices, image decoder coverage and future timezone phases. |
| Azalia, DRM Port, Framebuffer, Native Display, VMSVGA and Xash3D | Checked stated phase status and dependencies. The DRM port is expressly unplanned, and the VMSVGA roadmap marks its implementation as unstarted. | Audio hardware, native display and GPU driver behavior, physical framebuffer modes, and game integration with legally supplied game assets. |

## Pending evidence and areas still requiring audit

| Pending item | Evidence already obtained | What remains to establish |
| --- | --- | --- |
| Linux profile reproducibility and skip reporting | CDN returned 404 for a locked artifact. linux-hello used its documented base fallback and reported skips only in the detailed serial output. | Find a complete hash-matched archive and rerun the dynamic ELF, BusyBox and X11 reference tests along with the guest transport scenario. Static musl and the restart gate were subsequently verified. |
| Files duplicate-name cap | Host reproduction and loop bound recorded in L3. | Run the 99-collision case through the UI and test error reporting and name-length limits independently. |
| Image recovery and Files concurrency | H2/H5/H6/M11 have controlled host evidence. The separate roots and payloads were disposable. | Validate guest behavior on supported cross-volume filesystems, competing real writers and injected failures on a disposable block device. Preserve evidence for power loss during each recovery stage. |
| Hardware, image safety and security | Reviewed selected storage, device, locking, architecture and randomness paths. The official elevation, IOMMU and USB hotplug scenarios ran. Real hardware and concurrent installed-disk writeback were not exercised. | Audit on hardware or appropriate emulation for NVMe writes, DMA/IOMMU isolation, interrupts, USB, audio, SMP stress, power loss, crash consistency and recovery. Review privilege boundaries and capability policy against their owning design documents. |
| Userland and compatibility | Base guest tests plus targeted source inspections. Optional Linux and proprietary Win32 reference tests were skipped. | Run the full fixture-backed Win32 and Linux/X11 matrices, broader POSIX conformance, and loader stress cases beyond the five guest scenarios, desktop visual/input scenarios and persistent external ports with redistributable or locally supplied assets. Review the remaining stubs' return values individually. |
| Remaining roadmaps and third-party components | Inventoried project documents and sampled claims with direct cross-checks. Upstream vendor and port source was excluded from broad project-owned code searches. | Trace each remaining completed milestone to implementation and negative coverage, inspect port glue and build selections, and separately audit imported code where it participates in runtime behavior. Exhaustiveness across the entire tree has not been demonstrated. |

## Reproducing the high-severity controls

Run from the audited checkout on Linux. The commands write to a new temporary directory. Use an sxfs-cli built from this revision. The C snippets below are diagnostic harnesses for the existing source. They are compiled outside the tree.

```bash
repo=$(git rev-parse --show-toplevel)
scratch=$(mktemp -d)
# Set this to the matching output directory if SAVANXP_OUTPUT_ROOT was overridden.
cli="$repo/build/tools/sxfs-cli"
src="$repo/subsystems/posix/userland"
cc "$src/coreutils/cp.c" "$src/coreutils/coreutils.c" "$src/file_copy.c" -o "$scratch/sx-cp"
cd "$scratch"
printf abcdef > item
./sx-cp item ./item
wc -c item
```

H1 returns success and prints zero bytes. The comparable guest run executed the installed /bin/cp and observed the same change from six bytes to zero.

For H2 and H6, link this control against the same file_copy.c. The move test uses EXDEV to select the cross-volume implementation regardless of the host mount layout.

```c
#include "file_copy.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static struct file_copy op;
static int inject_error, entries, injected;
struct dirent *__real_readdir(DIR *);

int __wrap_rename(const char *from, const char *to) {
    (void)from;
    (void)to;
    errno = EXDEV;
    return -1;
}
struct dirent *__wrap_readdir(DIR *dir) {
    if (inject_error && op.state == FILE_COPY_COPYING && entries == 1 && !injected) {
        injected = 1;
        errno = EIO;
        return NULL;
    }
    struct dirent *e = __real_readdir(dir);
    if (e && op.state == FILE_COPY_COPYING &&
        strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) ++entries;
    return e;
}
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    inject_error = strcmp(argv[1], "arrive") != 0;
    int flags = strcmp(argv[1], "copy") == 0 ? 0 : FILE_COPY_MOVE;
    int r = file_copy_begin(&op, "src", "dst", flags);
    int added = 0;
    if (r == 0) {
        do {
            if (!inject_error && !added && op.state == FILE_COPY_REMOVING) {
                FILE *late = fopen("src/late", "w");
                if (!late) return 3;
                fputs("arrived after copy", late);
                fclose(late);
                added = 1;
            }
            r = file_copy_step(&op);
        } while (r > 0);
    }
    printf("result=%d errors=%u injected=%d added=%d\n", r, op.failures, injected, added);
    return 0;
}
```

Save the snippet as $scratch/probe.c, then run the following commands from $scratch.

```bash
cc -I"$src" probe.c "$src/file_copy.c" -Wl,--wrap=rename -Wl,--wrap=readdir -o probe
for mode in arrive copy move; do
    mkdir -p "$mode/src"
    printf A > "$mode/src/a"
    printf B > "$mode/src/b"
    (cd "$mode" && ../probe "$mode" && find . -type f | sort)
done
```

All three cases report result=0 and errors=0 on the audited snapshot. In arrive, both original files reach dst and late disappears. With a read error, copy leaves two source files and one destination file. The move leaves only one destination file.

For H3, compare the same extraction directory with a newly created one. The CLI deletion operates only on the image created in this example.

```bash
mkdir -p persistence
cd persistence
printf payload > payload
printf 'mkdir\tbin\nfile\tbin/doomgeneric\t%s/payload\n' "$PWD" > manifest
"$cli" create audit.img 8192
"$cli" apply audit.img manifest
"$cli" extract audit.img reused
"$cli" rm audit.img /bin/doomgeneric
"$cli" extract audit.img reused
"$cli" extract audit.img fresh
sha256sum reused/bin/doomgeneric
test ! -e fresh/bin/doomgeneric
cd ..
```

For H4 and H5, run the following in the temporary directory with `PYTHONPATH="$repo/tools" python3`. The H4 wrapper injects an I/O error only for SEEK_DATA. The H5 sentinel prevents all update writes.

```python
from pathlib import Path
from unittest.mock import patch
import errno, fcntl, os, sxfs_sync, update_disk

source, copy = Path("source-bytes"), Path("sparse-copy")
source.write_bytes(b"ABCDEF")
real_open = Path.open

class ReadWithFailedExtent:
    def __init__(self, f):
        self.f = f
    def __enter__(self):
        return self
    def __exit__(self, *exc):
        self.f.close()
    def __getattr__(self, name):
        return getattr(self.f, name)
    def seek(self, offset, how=os.SEEK_SET):
        if how == os.SEEK_DATA:
            raise OSError(errno.EIO, "audit I/O error")
        return self.f.seek(offset, how)

def open_for_probe(path, *args, **kwargs):
    f = real_open(path, *args, **kwargs)
    return ReadWithFailedExtent(f) if path == source else f

with patch.object(Path, "open", open_for_probe):
    sxfs_sync.copy_preserving_holes(source, copy)
print(source.read_bytes().hex(), copy.read_bytes().hex())

image = Path("lock-test.img")
image.touch()
with Path("lock-test.img.lock").open("a+") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    with patch.object(update_disk, "update", return_value=41) as stage:
        print(update_disk.update_image(image, None, Path(".")), stage.call_count)
```

On the audited snapshot H4 prints 414243444546 and 000000000000. H5 prints 41 and 1, indicating the updater entered the guarded operation despite the existing exclusive lock. If testing a corrected H5 implementation that waits for the lock, use a separate owner process and a timeout releasing the lock.

## Evidence retention

The local audit workspace for this run was `/tmp/sx-audit-788e`. It contains normal-build.log, build.log, test-host.log, persistence.log, per-scenario logs, the disposable extraction control under negative, the cp and move harnesses, the serialized-favorites and SxGL probes, and the controlled serial producer. The additional guest diagnostic, its source and original serial output are under stdio. It was booted as the smoke runner in a *separate copy* of the guest disk, so its completion marker is evidence of a measurement, independent of the unmodified official smoke result. The later directory-error control is under dirprobe. The reference-matched Linux programs are under static, with the first and corrected manual-install logs kept separately. Temporary files may be removed by the host. The snapshot, source locations, input conditions and expected-versus-actual results above are the durable evidence record.
