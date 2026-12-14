# Filemote

Filemote is a native GTK 4 file explorer for Linux. It pairs keyboard-driven navigation, split panes, and a searchable command palette with Quillmote’s compact title-bar menus, rounded tabs, and system light and dark appearance.

## Build and run

Requires a C compiler, GNU Make, `pkg-config`, GTK 4.12 or newer, the libarchive and zlib development packages, and `glib-compile-resources` from the GLib development tools. On Debian-based systems the archive development packages are `libarchive-dev` and `zlib1g-dev`.

```sh
make
./filemote
./filemote ~/Documents ~/Downloads
./filemote --split ~/Documents ~/Downloads
```

Filemote opens Home on the first launch. On later launches without arguments, it restores the tabs, active tab, and split panes from the last window you closed. Drag tabs in the title bar to reorder them. Pass directories to open those locations directly. With `--split`, the first two directories open in one tab with a pane for each directory.

Use `make check-deps` to check the application dependencies. For libraries installed outside the standard search paths, point `PKG_CONFIG_PATH` at their `.pc` directory. You can also supply `ARCHIVE_CFLAGS` and `ARCHIVE_LIBS` for libarchive and zlib. These flags are independent of `CPPFLAGS` and `CFLAGS`.

To add Filemote to the application menu, run `make install PREFIX="$HOME/.local"`. The desktop launcher expects `~/.local/bin` to be on your path.

## Shortcuts

| Shortcut | Action |
| --- | --- |
| Ctrl+K | Search and run commands |
| Ctrl+L | Enter a path or URI |
| Ctrl+F | Filter filenames in the current folder |
| Type a name with the file view focused | Select a matching file or folder. Repeat a letter to cycle through matches. |
| Alt+Left / Right / Up | Go back, forward, or to the parent folder |
| Ctrl+T / Ctrl+W | Open or close a tab |
| Tab / Shift+Tab | Cycle focus between Places, the tab strip, and the active file pane |
| Ctrl+Tab / Ctrl+Shift+Tab | Switch tabs |
| Left / Right with the tab strip focused | Switch tabs and keep focus on the tab strip |
| Down with the tab strip focused | Focus the active file pane and select the first file if nothing is selected |
| Up / Down in Places | Move between locations. Press Enter to open the focused location. |
| F3 / F6 | Toggle split view or focus the other pane |
| F5 | Refresh the active folder and reload the inspector preview |
| F7 / Shift+F7 | Copy or move the selection to the other pane |
| Space / Ctrl+I | Toggle the inspector |
| Ctrl+1 / Ctrl+2 | Switch between list and grid views |
| Ctrl++ / Ctrl+- / Ctrl+0 | Zoom in, zoom out, or reset Grid View |
| Ctrl+scroll | Zoom the grid under the pointer |
| Ctrl+. | Toggle hidden files |
| Ctrl+D | Bookmark or unbookmark the current folder |
| Ctrl+Shift+N / Ctrl+Alt+N | Create a folder or an empty file |
| F2 | Rename the selection |
| Delete | Move the selection to Trash or permanently delete it from Trash |
| Shift+Delete | Permanently delete the selection |
| Ctrl+X / Ctrl+C / Ctrl+V | Cut, copy, and paste files |

Click a list column to sort it and drag the header boundary to resize it. Right-click a column header or choose **View → Columns** to change which columns appear. Drag a row by its handle in the picker to reorder it, or drag the headers directly. With a handle focused, Ctrl+Up and Ctrl+Down also move the row. The column layout is shared across tabs and split panes and saved between launches. File metadata that the filesystem does not supply appears as a dash.

Each pane keeps its own location and history. Click the empty space in the address bar to type a path or URI. Press Enter to open it, or click away to return to the breadcrumbs. Click a parent breadcrumb to go to that folder. File previews include image thumbnails and the first 32 KiB of supported text files.

Select a video to play it in the inspector. Click Play to start, then use the player controls to pause, seek, or adjust volume. Playback formats depend on GTK’s media backend and the installed codecs.

Select a folder or a supported archive to see a scrollable list of its contents in the inspector. Folder previews show immediate children and follow the Show Hidden Files setting.

The inspector shows up to 1,000 entries or 1 MiB of names. **Partial preview** means the list may be incomplete. Folder previews scan up to 10,000 entries including hidden items, then sort the visible sample. For compressed tar and 7-Zip previews, Filemote stops before skipping more than 64 MiB of declared member data. These limits apply only to previews.

Drag the handle below any inspector preview to resize it, or focus the handle and press Up or Down. Filemote uses the same preview height for every file type and remembers it between launches.

In Grid View, use the sort button beside the folder path and the zoom controls in the status bar. Each folder remembers its list or grid view, grid zoom, sort column, and sort direction. Drag the dividers beside the sidebar and inspector to resize them. Filemote remembers each width. Press F5 to retry a restored folder that is temporarily unavailable.

Press Ctrl+F to filter filenames. Characters must appear in order, with gaps allowed. The filter ignores case and spaces in the query, so `r p t` matches `Report.txt`.

The status bar shows how many items match a filter and the total size when every selected item is a regular file with a known size. The summary follows the active pane.

Devices shows connected drives and USB volumes as the desktop detects them. Click an unmounted volume to mount it and open it in the current pane. If a drive disconnects, its open tabs or split panes switch to Home. The Network section lists connected shares and Linux network mounts, including SMB and NFS automounts configured in `/etc/fstab`. Opening an automount lets Linux connect to the share on demand.

Right-click a removable drive or volume under **Devices**. **Format Volume…** erases the selected volume. **Format Entire Drive…** erases all partitions, creates a GPT partition table, and formats one new volume using the available space. The confirmation shows the device path and capacity and lets you enter an optional volume name. The filesystem list comes from UDisks2 and includes formats such as Btrfs, XFS, NTFS, and exFAT when their formatters are installed. Filemote protects system and home drives and requires UDisks2 to unmount each affected volume before formatting.

For an entire drive, check the partition table type and partition count in the confirmation dialog. Filemote compares the [UDisks2 partition list](https://storaged.org/doc/udisks2-api/latest/gdbus-org.freedesktop.UDisks2.PartitionTable.html) with the kernel’s view before erasing the drive and after each unmount. If the layout changes or cannot be verified, formatting stops. Open Format again to review the current drive.

Choose **Unmount** to release a mounted volume while keeping the drive connected. **Eject Drive** or **Safely Remove Drive** releases the whole drive when the hardware supports it. Filemote reports when a volume is busy so you can close what is using it and retry.

## File transfers

F2 renames the selected item. On native filesystems, Filemote leaves both items untouched if another process claims the new name first. If the filesystem cannot guarantee this, Filemote refuses the rename. For non-native locations, the GIO backend handles the rename.

F7 copies the selection to the other pane. Shift+F7 moves it. Both commands are disabled while either pane opens a different folder. Paste, file creation and archive commands are disabled while the active pane navigates. Refreshing the same folder leaves transfers available.

Drag selected files or folders into either pane, onto a folder, or onto another tab. Hover over a tab to switch to it before dropping. Within Filemote, a drop normally moves items on the same filesystem and copies them across filesystems. Hold Ctrl to copy or Shift to move. Ctrl-drop into the original folder creates a uniquely named duplicate, such as `report (copy).txt` or `report (copy 2).txt`. Files dropped from other apps are copied.

Filemote stages copies in a private folder, compares regular files byte for byte, and syncs the data before publishing it. Publishing and same-filesystem moves use filesystem operations that leave existing destination files in place. The status bar shows transfer progress and has a stop button. Stopping preserves completed items and lets an item already being finalized finish.

When copying a read-only folder, Filemote restores its permissions immediately after the copy appears at the destination. If restoration or syncing fails, Filemote reports the problem and keeps the original. An interruption during this step can leave the new folder accessible only to its owner with mode `0700`.

For a cross-filesystem move, Filemote syncs the destination, checks that it still matches, and removes the source automatically. If cleanup fails before anything is deleted, Filemote tries to restore the original at its old path without overwriting anything. The published destination copy stays in place.

When moving a folder across filesystems, Filemote preserves hard links between regular files anywhere inside that folder. If the destination cannot create the links, the move stops before the folder appears and the original stays in place. Links outside the folder and items moved separately cannot share the new file across filesystems. Ordinary copies and duplicates still create independent files.

If the original path is occupied, cleanup has already removed some items, or the process is interrupted, Filemote keeps the remaining source in a hidden `.filemote-move-*` folder. On the next launch it checks the destination again before resuming cleanup. A missing or changed destination leaves the remaining source protected and produces a status message. Previously created `.filemote-recovery-*` folders are separate from the move journal and keep their contents.

Cross-filesystem moves stop if the source contains a mount point, including a bind mount, or if Filemote cannot verify the mount identity. If this happens after the copy is published, the destination copy stays in place. Cleanup also checks mount boundaries when it resumes.

Transfers need a mounted destination that supports syncing and publishing without overwriting. Support varies by network filesystem and backend. A process interruption can leave a hidden `.filemote-copy-*` staging folder at the destination. Filemote reports staging cleanup failures during normal operation.

After a file operation, Filemote refreshes panes showing affected folders, including folders still opening and paths inside a moved or removed directory. Move recovery and device formatting can affect multiple locations, so they still refresh every pane.

## Development checks

Run `make check` for the filesystem, preview, settings, column and device formatting tests. The formatting tests simulate UDisks2 and block devices in temporary directories.

To run just the transfer suite, use `make build/test-transfer && ./build/test-transfer`. Its only library dependency is GIO with Unix support. Run `make check-build` to test custom compiler flags and the standalone transfer build in a temporary directory.

To include cross-filesystem move recovery, set `TMPDIR` to a writable directory on a different filesystem from `build/`. For example, run `TMPDIR=/dev/shm make check` when the project is on disk. The interruption tests launch fresh workers and verify the files left behind before retrying or resuming the transfer.

Run `make check-ui` with a GTK display or `xvfb-run -a make check-ui` under Xvfb. These tests cover tab and pane history, bookmark navigation, selection, inspector refresh and resizing, late preview completion after shutdown, command dispatch, pending Rename and Delete prompts, Cut and Paste, column controls, drag and drop, and settings saved by overlapping windows. They use a private clipboard provider and simulate drag events, mount removal, busy devices, cancellation and delayed mount replies. The playback test uses a synthetic media stream and needs no codecs.

The following targets keep their objects and binaries separate from the normal build.

| Command | Checks |
|---|---|
| `make check-strict` | Build with warnings treated as errors and run the non-UI tests. |
| `make check-sanitize` | Run AddressSanitizer and UndefinedBehaviorSanitizer with leak detection for non-UI tests. |
| `make coverage` | Build with GCC instrumentation, run the tests and print per-file line and branch coverage with gcov. |

Add `CHECK_UI=1` to any of these targets to include GTK tests. Leak detection is disabled for the combined sanitizer run. For example, on a system where `/dev/shm` is on a different filesystem from the project, run `TMPDIR=/dev/shm xvfb-run -a make -j4 check-strict CHECK_UI=1`.

GitHub Actions tests both the runner's GTK and GTK 4.12.5. It checks the build flags and requires all six cross-filesystem tests to pass without skips.

## Archives

Right-click a selection and choose **Compress…** to create a ZIP or tar.gz archive. Use **Extract Here** to extract beside the selected archive or **Extract To…** to choose a destination. Each archive is extracted into a new folder named after the archive. A standalone `.gz` decompresses to a single file. Extraction supports ZIP, 7-Zip, tar, tar.gz, tar.xz, and tar.zst.

Filemote asks before exceeding 100,000 entries or 4 GiB of output across the selected archives. The count includes folders created for nested paths. Compressed-stream verification has a separate 4 GiB allowance. **Cancel** discards the current staged output and stops the remaining extractions. Completed archives stay in place. **Continue** lifts these limits for the current selection only.

When the destination reports free space, Filemote checks it before extraction and during writes. It aims to leave 1% of the filesystem free, up to 16 MiB. These checks remain active after **Continue**. Free space can change during extraction.

Filemote stages the output on the destination filesystem, checks the contents of newly created archives, and publishes completed results without overwriting existing items. It preserves the original files and archives. Extraction uses a numbered name when the output name is taken. Use mounted filesystem paths for local or network sources and destinations. Corrupt archives, password-protected archives, and unsafe entries produce an error. Filemote extracts regular files, folders, and relative symbolic links whose targets contain no `..` components. Run `make check` for archive regression tests.

Both visible panes update as files change. During a download, Filemote updates the displayed file size about once a second and pauses those updates while you scroll. Renames, additions, removals and F5 still work during scrolling. Background tabs group filesystem notifications and refresh when you return to them.

If a selected item is replaced, the replacement loses the selection. Before renaming, moving, trashing or permanently deleting a selected item, Filemote checks that it still matches the entry you selected. If the check fails, refresh the folder and select the item again. For a symbolic link, the check applies to the link itself.

If a refresh fails, Filemote clears the outdated listing and selection. File operations in that pane and transfers into it stay disabled until a folder loads successfully. Press F5 to retry or navigate elsewhere. If opening another folder fails, the current listing and selection stay available.

Trash and remote URI support depend on the desktop’s GIO backends.

## Settings

Filemote stores preferences and session details in `$XDG_CONFIG_HOME/filemote/settings.ini` or `~/.config/filemote/settings.ini`. Each window merges bookmark additions and removals when saving and writes only the preferences it changed. If two windows change the same preference, the last one to save that change wins. The last window you close determines which tabs reopen.

For remote locations, Filemote keeps the username, host, port and path in labels and saved settings. It removes embedded passwords, URI authentication parameters and common token or signature fields. Older bookmarks, tabs and folder preferences are cleaned on the next successful save. Backups are unchanged.

Use your desktop’s sign-in prompt or an authenticated mount. Filemote cannot identify secrets in arbitrary paths or custom parameters. A saved link that required a temporary token may need a fresh sign-in.
