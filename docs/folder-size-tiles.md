# Folder sizes in tile, icon and content views

Tiles, medium/large/extra-large icons and Content show the sum of logical file lengths beneath each filesystem directory.
This is not allocated disk space: sparse/compressed files and hard links follow
per-entry logical-size semantics. Small icons, List and Details retain their existing labels.

`FolderSizes` runs up to four resumable scans on one worker in 12 ms /
1,024-entry slices. Local walks use background CPU and I/O priority and
pause for 4 ms after about 48 ms of work. Among eligible rows, the scheduler
favors scans with less work done so small folders can finish early. A long
automatic scan (over 250 ms of work) is parked, with its progress kept, whenever
other visible rows are waiting to start, and resumes once a slot is free.
Explicit calculations receive every other slice (fair across manual requests),
with up to 8,192 entries per slice under the same 12 ms deadline. These are scheduling budgets, not guarantees on individual filesystem
calls. Directory I/O and persistent-cache I/O never run on the window thread.
Directories are listed in 64 KiB batches through one directory handle
(`FileFullDirectoryInfo`, with a `FindFirstFileEx` fallback); the handle that is
opened is checked to be the directory itself, never a link target.

The normal automatic budget is 3,000,000 entries or 60 s of active work.
Crossing it slows a visible walk instead of throwing away its cursor.
Local walks share a 120 ms pause between over-budget slices. Short new
rows take precedence. Offscreen sort requests do not keep an over-budget walk
alive. Manual requests may also read offline metadata, so promoting a walk to
manual can require a fresh traversal.
Rows allow up to 150 ms for a first index answer, only on a new request and
only if the service may answer. An unavailable answer ends this IPC wait, not
a separate navigation debounce or failure backoff.
A change inside a folder while it is walked no longer restarts the walk (busy
folders such as browser profiles never finished). The walk completes, its total
is shown as an unverified snapshot, and a refresh follows one second later that
reuses every watched subtree that did not change.

Removing visible requests cancels their generation and requests cancellation of
pending synchronous worker I/O. Scans cannot publish into a replacement request.

At a drive root, visible child directories may walk after a 80 ms navigation debounce
when the index has no current answer. Offscreen root rows requested for sorting
remain index-only; opening the overview never walks or recursively watches the
volume itself. Ordinary visible root children use the normal budget. Windows,
Program Files and ProgramData (including their children) use a shorter 150,000
entry / 2.5 s budget; visible rows then continue at the reduced pace; a click prioritizes the full calculation.

Local fixed disks without a known seek penalty scan automatically. Known spinning
disks use the index or a manual walk. Child rows in a UNC share or a Windows
SMB mapped drive can start shallow probes and automatic size walks immediately.
Pulse checks the local DOS device mapping once per drive letter in each batch.
Only explicit Windows SMB mappings qualify. The original drive path is retained
for reads and cache keys. These rows bypass local indexing and recursive watches.
With automatic sizing enabled, a network listing also requests one screen
on each side (up to 128 rows per side). Only visible rows request emptiness probes.
Nearby folders keep their scan progress when they leave the viewport. Rows
outside this window lose their automatic cursors but keep cached totals.
Up to two automatic network walks take turns on the worker. Parked walks rotate
back into these slots without restarting. Probes and scan slices use normal
thread priority for network I/O to keep making progress under CPU load.
During rapid viewport changes the worker yields after six automatic network slices.
After 3 seconds of active scanning, automatic network walks share a separate
24 ms interval measured from the start of a slice. A slice that reads fewer
than eight entries and directory opens combined adds no extra delay.
Ongoing progress updates are coalesced at 200 ms intervals. Completion
and the first progress update are published immediately.
A manual click bypasses automatic pacing and the automatic budget.
Returning rows can show previous totals immediately while awaiting refresh.
Share roots, drive roots, non-SMB remote drives and removable media require
clicking the size label. Network/driver latency can still delay a
worker operation; first-time enumeration of very large trees is not instantaneous.

The cache retains up to 4,096 directory totals in `folder_sizes.json` in Pulse's
data directory. On restart, cached totals are explicitly stale until revalidated.
Recursive local watches invalidate affected ancestors; updates are debounced by
200 ms. Watched complete results are reused, with a five-minute fallback freshness
window when no active watcher covers them. Dropping a watch invalidates its cache.
Cache writes are ignored by the cache's own watcher to prevent a feedback loop.

An empty folder is `0 B`. Unreadable roots never become a false zero. Unreadable,
offline or skipped link subtrees produce a partial result. Name-surrogate reparse
points (junctions, symbolic links, mount points) are never traversed; other reparse
directories, such as OneDrive / Cloud Files sync folders, are the folder itself and
are counted (they were previously skipped, undercounting synced folders). Automatic
scans do not enumerate offline or recall-on-open directories, whose listing is not
on this device. An explicit
click retries offline directory metadata enumeration, which may contact its storage
provider; file contents are never opened. Links/junctions and unreadable directories
still remain partial rather than claiming a false exact total. Administrator rights
are not requested automatically. There is no byte-size cap or artificial 128-level
cutoff. A failed refresh retains any old value with an explicit cached label.
Manual, cached, partial and unavailable labels can be clicked to retry.

While a long scan runs, visited bytes are published at most once per 200 ms per
job, shown as a lower bound when there is no previously published value. In-flight frames are
counted once; completed scans replace progress with their final complete/partial
state. Stale epochs cannot publish progress. An available index estimate remains
visible during an automatic scan, until its completed result replaces it.
Size-sort updates are deferred while scrolling or dragging the scrollbar.

The first choice for local indexed NTFS folders is the index service's MFT/USN
backend. It builds directory aggregates from existing metadata once (linear in
index entries), retains directory totals only, and propagates subsequent USN size
changes along the old/new ancestor chains. Moving a directory transfers its cached
subtree total without enumerating descendants. Snapshot replacement resets the
aggregates; ordinary volume visibility polling does not. No MFT parsing or volume
access is added to the UI process.

Indexed totals are explicitly prefixed with **≈** because the
filename index can exclude entries and records one indexed name per MFT record
(hard-link aliases need not match directory-enumeration totals). A continuously visible automatic row is eligible for
enumeration after a 900 ms dwell. Offscreen rows keep a current estimate without
walking to verify it. Scrolling briefly through a row does not start verification.
A click requests a manual scan immediately. Old cache values are distinguished
from freshly measured values. A visible folder containing only hidden children
can look empty under the current filters but its bytes still count in the size label.
A lower bound rounds down; an unreadable folder is not an exact zero. Both methods measure logical lengths, not allocated space.

Requests use versioned, bounded batches over a cancellable dedicated pipe, off the
window thread. An answered estimate is normally polled again after 30 seconds, or earlier on invalidation. Missing/older services,
uncovered paths, unfinished snapshots, offline volumes, uncaught-up journals and
journal gaps fall back to background enumeration. Index recovery restores the fast
path. Late replies cannot overwrite a replacement scope or a manual exact scan.
Pipe failures have a 10-second retry backoff; an unresponsive request times out in
approximately 750 ms and cancellation does not wait for that timeout.

For an SMB regression check, run `pulse_folder_sizes_experience_test.exe --mapped-only`
from a disposable writable directory on a Windows SMB mapped drive. The test creates
its own `bench_data` subtree and compares the mapped and direct UNC paths to the
same data. Use `--mapped-scroll` there for continuous scrolling and large walks.
The tests leave the drive mapping unchanged. For direct UNC loopback tests use
`--unc-only` and `--unc-scroll` from a local working directory with a loopback share.

Targeted scanner regression: build `pulse_folder_sizes_refactor_test`, then run
`pulse_folder_sizes_refactor_test.exe --manual-only` (offline manual retry, progressive
lower bounds, a 5 GiB sparse file's logical length, and a 140-level extended path).
`--watch-only` checks watched invalidation and verified subtree reuse separately.

Targeted validation: build Pulse with `PULSE_WITH_SELFTEST=ON`, set
`PULSE_SELFTEST_CASE=folder-sizes`, and run `pulse.exe --selftest`, waiting for exit.
The test uses isolated files, exercises real recursive watches and cache reloads,
checks view-model wiring and size-label hit tests, and saves wide/narrow screenshots
at 100%, 125%, 150% and 200% in both themes under `bench_data/folder-sizes`.
This case also exercises the real pipe client against an isolated controlled server:
index updates, unavailability/recovery, exact-scan override and stalled cancellation.
Run `pulse_index_engine_test.exe --folder-sizes-only` for MFT metadata aggregation,
production USN application with real fixture-file sizes, moves/deletion, coverage,
gap handling, overflow/cycle rejection and a 200,000-file / 10,000-update benchmark.
