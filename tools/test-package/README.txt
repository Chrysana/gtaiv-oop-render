GTA IV render test
==================

Thanks for helping! This is a test build of a project that moves GTA IV's
graphics into a separate 64-bit program, so the game itself has more memory
to work with. It's been tested on an AMD card so far; this run shows how it
does on yours.

It takes about 15 minutes: two short play sessions of about 5 minutes each.
It works with the plain Steam version of GTA IV (no mods needed).


What to do
----------

1. Unzip this folder anywhere (the Desktop is fine).
2. Make sure GTA IV is closed.
3. Double-click RUN-TEST.bat. Windows asks whether to let it make changes:
   click Yes (the memory watcher needs it to read the game's memory). The
   test continues in a new window; follow what it says:
   - Step 1: start GTA IV from Steam, load your game, play about 5 minutes
     (walk, drive, look around), quit to the desktop. If the game crashes
     or closes at once, just start it again: the window waits for a game
     that keeps running.
   - Step 2: the window installs the test files. Do the same again. The
     first minute may stutter while shaders are built.
   - Answer the last question (anything that looked or felt different).
4. A file called GTAIV-render-test-results-<date>.zip appears on your
   Desktop. Please send that back.

Keep the window open while you play: it watches the game's memory from
outside, and it puts your game folder back the way it was at the end.

If something goes wrong
-----------------------

- Black screen, or frozen for more than 30 seconds in step 2: close the game
  (Alt+F4, or end GTAIV.exe in Task Manager). The test window carries on and
  still collects the logs; that result is useful too.
- A message "GTA IV: the renderer stopped" in step 2: click OK. The game
  closes (progress since your last save is lost), and the test window
  carries on. That's a useful result too.
- "Can't write to the game folder", or the window says the game's memory
  can't be read: close it, right-click RUN-TEST.bat and choose "Run as
  administrator".
- If Windows asks whether to run the .bat file ("Windows protected your
  PC"), click "More info", then "Run anyway". Some antivirus programs may
  also be wary of the test's d3d9.dll; it's only loaded by GTA IV itself.
- If the window was closed half-way, run UNINSTALL.bat: it removes the test
  files and puts back anything it moved.

What it changes, and what it sends back
---------------------------------------

During step 2 only, it puts these in the game folder: d3d9.dll (the test),
dxvk_d3d9.dll (DXVK), D3D9Proxy.ini and a renderhost folder. If the game
folder already had files with those names, they're moved into
_render-test-backup and put back at the end. Nothing else on the PC is
changed.

The results .zip has the test's logs, the memory readings, your game's
graphics settings file, and a short summary: Windows version, CPU, RAM,
graphics card and driver version, monitor sizes, and the names of the files
in the game folder. The logs include the game folder's path.

Files in this package
---------------------

RUN-TEST.bat, UNINSTALL.bat       start the test / undo it
files\run-test.ps1               the script they run (plain text, readable)
files\AddrSpaceMon.exe           watches the game's memory from outside (read-only)
files\game\d3d9.dll              the test: passes the game's graphics on
files\game\dxvk_d3d9.dll         DXVK 3.1.1, 32-bit (see DXVK-LICENSE.txt); only
                                 used if RenderHost.exe can't start
files\game\D3D9Proxy.ini         the test's settings
files\game\renderhost\           RenderHost.exe (draws the frames), DXVK 3.1.1
                                 64-bit as d3d9.dll, and its dxvk.conf
LICENSE.txt                      this project's licence (gtaiv-oop-render)
DXVK-LICENSE.txt                 DXVK's licence
