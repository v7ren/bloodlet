<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/wordmark-white.svg">
  <img src="docs/wordmark.svg" alt="bloodlet" height="56">
</picture>

Finds out what fills a Windows drive, and clears the build trash. It has a console program with an MCP server for AI agents (`cli`) and a desktop window (`gui`). Written in [Blood](https://github.com/anomalyco/blood) 0.0.26, which is pre-alpha.

![The Cleaner page: folders as rings with build trash in red, and the list of what will be cleaned](docs/cleaner.png)

## Install

Download `bloodlet-0.1.0.msi` from [Releases](https://github.com/v7ren/bloodlet/releases) and open it. It installs for your user only, without administrator rights, and adds bloodlet to the Start menu. The installer is not signed, so Windows may show "Windows protected your PC".

Or download only the program you want: `bloodlet-gui.exe` is the window, `bloodlet.exe` the console program and MCP server. Neither needs installing.

If Windows says `VCRUNTIME140.dll` is missing, install the [Microsoft Visual C++ Redistributable](https://aka.ms/vs/17/release/vc_redist.x64.exe).

Uninstall it in Windows Settings > Apps. The log stays in `%USERPROFILE%\.bloodlet`.

**This program deletes files, and build trash is deleted for good.** Read the list before you confirm.

## Commands

```
bloodlet scan PATH [--json]     what takes the space, largest first
bloodlet trash PATH             build trash that clean would delete
bloodlet log PATH [--project NAME] [--kind KIND] [--note TEXT]
bloodlet list                   the logged trash
bloodlet clean [PATH|ID ...]    print a plan; without arguments, for all logged trash
bloodlet clean --yes PLAN_ID    carry out that plan
bloodlet mcp                    the MCP server
```

A plan works once, and every folder is checked again just before it is cleaned. Sizes are bytes on disk. In the trash, list and plan output, and in the window's delete dialog, a hardlinked file counts once per folder. `scan` and the window's lists count every name of it, as Explorer does.

The log and the plans are kept in `%USERPROFILE%\.bloodlet`. Set `BLOODLET_HOME` to use another folder.

## Add it to Claude Code

```powershell
claude mcp add --scope user bloodlet -- "$env:LOCALAPPDATA\Programs\bloodlet\bloodlet.exe" mcp
```

That is where the installer puts it; use the full path of `bloodlet.exe` if yours is elsewhere.

Tools: `log_trash`, `list_trash`, `scan_folder`, `find_trash`, `preview_clean`, `clean`, `forget_trash`. Only `clean` deletes, and it needs the plan id from `preview_clean`. Nothing makes an agent show you the plan first, so keep the permission prompt on for `clean`.

## What it deletes

**For good:** build trash it can prove.

| Folder | Proof |
|---|---|
| `target` | `Cargo.toml` beside it, and cargo's own files inside |
| `node_modules`, `.next`, `.turbo` | `package.json` beside it |
| `__pycache__` | only `.pyc` files inside |

**To the Recycle Bin:** any other folder, but only if it was logged. This frees no space until you empty the bin. If Windows cannot recycle it, it stays where it is.

**Never:**

- drives, network paths, and anything that is a link or is reached through one
- Windows, Program Files, ProgramData, `AppData\Local\Programs`, and bloodlet's own folder
- your profile, everybody else's, AppData, Desktop, Documents, Downloads and similar folders themselves
- a folder with `.git` in it, and anything inside `.git`
- `.cargo` and `.rustup` themselves
- `node_modules`, `.next` and `.turbo` in AppData (except Temp) or in a dot folder of your profile such as `.vscode`: those belong to installed programs

A folder that a program is using is skipped and reported as "in use". That includes a folder with a running program in it, which goes by files named `.exe`, `.dll`, `.node` and `.pyd`.

### By hand, in the window

The window can also recycle or permanently delete any folder or file you pick, trash or not. The "never" list above still holds, with one difference: something with a git repository in it, bare ones included, can go to the Recycle Bin, but never be deleted for good. (Recognised trash is not searched for repositories inside.)

Agents and the command line cannot do this: they refuse a plan the window made by hand, and leave its interrupted deletions to the window.

## The window

It has two pages, in the top bar or with Ctrl+1 and Ctrl+2.

**Cleaner** shows a drive as rings. Red is trash. Black is the way to what you point at. Click a folder to look inside, and the middle to go back. The list beside it has all trash of the shown drive or folder. Recognised build trash starts selected. What somebody or an agent logged starts unselected, so look at it first, and so does what changed in the last 7 days. The search only hides rows: the red button cleans everything selected, and the page says how many of those are not shown. You can sort by size, age or name. The red button shows every path and asks before it cleans. Little trash is drawn wider than it is, so you can see it on a full drive.

**Tree** shows every folder with its size, and the largest files. Type a folder there to look at just that one.

The window keeps the scan of every drive and folder you looked at, with its open folders, selection, sort and filter, until you close it. Going from one page to the other clears the filter. "Scanned 12 min ago" says how old the numbers are. **Rescan** (F5) scans the shown root again, and **Refresh this folder** in the right-click menu (Ctrl+R) just one folder, unless a scan that holds it is running. One root is scanned at a time; you can look at another meanwhile. Before it deletes anything the window measures it again, so the dialog never shows an old size.

## Known limits

- A Rust target folder that `CARGO_TARGET_DIR` put somewhere else has no `Cargo.toml` beside it, so it is not recognised. Log it to recycle it, or delete it by hand in the window.
- The Recycle Bin takes a path, not an open folder. bloodlet checks that it is the right folder just before and just after the move. If something swaps it in that instant, the wrong folder lands in the bin and the result says so.
- Files packed with `compact /exe` (CompactOS) count as 0 bytes on disk.
- `node_modules`, `.next` and `.turbo` below a folder named `resources`, or inside another `node_modules`, are not recognised on any drive, because desktop apps ship theirs there. An installed program with another layout, such as one in `D:\tools`, still looks like a project, so read the plan.
- Searching a whole drive takes a while: on this PC, `trash D:\` took 29 s and `scan D:\` 18 s, for 4.6 million files. The first scan after a restart is slower.
- The MCP server does one thing at a time. A long scan delays other calls and cannot be cancelled.
- MCP answers list at most 200 folders, plus a count of the rest. `scan_folder` lists up to 1000.
- Your own projects in AppData or in a profile dot folder (such as agent worktrees in `.codex`) get the same refusal for `node_modules`, `.next` and `.turbo`. Their Rust `target` folders are cleaned as usual.
- "Freed" is the change in the drive's free space, so other programs affect it.
- An interrupted deletion is finished by the next `clean`; `list` shows it until then. If its renamed folder was moved or deleted meanwhile, it is reported as missing.
- The window does not save scans to disk, because folders change while it is closed. It starts empty every time.
- Kept scans take memory: about 510 MB for C:, D: and E: here, with 2.5 million folders. Above 5 million folders the window forgets the scan shown longest ago, and says so.
- Trash that agents logged outside the shown drive or folder is listed once you pick that one.
- bloodlet trusts its own log. A program that can write to it could make a `clean` delete a folder whose name starts with `.bloodlet-`.
- Unrecognised folders with very long paths inside cannot be recycled, so they are refused.

## Build

You need Windows 11, Blood 0.0.26 and LLVM/Clang 23. In PowerShell, from this folder:

```powershell
$env:PATH = "$env:LOCALAPPDATA\Programs\Blood\bin;C:\path\to\llvm\bin;$env:PATH"
blood check
blood build bloodlet.main --release -o dist\bloodlet.exe
blood build bloodlet_gui.main --release -o dist\bloodlet-gui.exe
wix build installer\bloodlet.wxs -arch x64 -pdbtype none -o dist\bloodlet-0.1.0.msi
```

The last line needs WiX 5. `installer/NOTICES.txt` holds the licenses of Blood and the parts it includes.

Tests make their files in a folder you choose:

```powershell
$env:BLOODLET_TEST_DIR = "C:\some\empty\folder"
blood test --skip-tag recycle
```

`python cli\e2e.py dist\bloodlet.exe C:\some\empty\folder` tests the built program, MCP server included. It leaves its files there.

Without `--skip-tag recycle`, two tests put three tiny things in your real Recycle Bin.
