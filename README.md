# PVDXos

The real-time operating system for Brown Space Engineering's second satellite, Perovskite Visuals and Degradation eXperiment ([PVDX](https://www.brown.edu/news/2021-04-21/cubesat)).

![PVDXos Diagram](pvdxos.png)

# Project Setup and Toolchain Installation Guide

Our OS is designed to run on the SAMD51 microcontroller. Therefore, to run our code, we use a development board with that chip (the Adafruit Grand Central), which the club provides to members.

Some key terms you will see below are:

- SEGGER J-Link - a debug probe which allows us to connect our PCs to the microcontroller and load/debug code.
- GDB - the GNU Debugger. If you haven't taken Intro Systems yet, you can check out [this video](https://www.youtube.com/watch?v=8kU35Rbquzc) we've co-opted from them to show how it works.
- Make/Makefile - a tool we use to speed up building the project. Commands which start with `make` are reading from the Makefile in that directory to determine what further commands to execute.

Most new members reading this should start at [Toolchain Installation](#toolchain-installation) below to set up their computer, then come back to Building and Running.


## Toolchain Installation
---
### Windows

PVDXos uses GCC (GNU C Compiler) to create an executable. GCC can't be ported to Windows, so we need to virtualise a Linux environment 
for our toolchain. One of the standard solution is to use WSL (Windows Subsystem for Linux). 

As such, each instruction needs to be executed either in a Windows environment, or in the virtualised Linux environment. Each of the 
following steps is thus prepended either by \[🪟WIN\] or \[🐧WSL\] to indicate which environment to run it in. 

1. \[🪟WIN\] Install Windows Subsystem for Linux (WSL):

   - Run `wsl --install` in PowerShell (as Administrator).
   - Follow prompts and restart your computer as required.

2. \[🪟WIN\] Install [`usbipd`](https://github.com/dorssel/usbipd-win/releases) to pass USB connections through to WSL

3. \[🪟WIN\] Download the 64-bit DEB SEGGER [J-link installer](https://www.segger.com/downloads/jlink/). 

   Once you've downloaded the installer, move it from your Windows Downloads folder to your WSL home directory, accessible
   from the File Explorer. Look for the highlighted directory on the File Manager sidebar. 

   ![Look for the highlighted directory on the File Manager sidebar](./misc/WSL_home_dir.png)

4. \[🐧WSL\] Install ARM toolchain for Linux:

   - `sudo apt install gcc-arm-none-eabi`

   You can enter wsl by typing `wsl` from a windows terminal. 

5. \[🐧WSL\] Install GDB Multiarch and other build tools:

   - `sudo apt install gdb-multiarch`
   - `sudo apt install build-essential`
   - `sudo apt install clang-format`
   - `sudo apt install usbutils`

6. \[🐧WSL\] Install the SEGGER J-Link tools from the command-line: 
   
   - `sudo apt install ~/JLink_Linux_V{version number}_x86_64.deb`

7. \[🐧WSL\] Add the installed J-link tools to your default `PATH`: 

   - Run `nano ~/.bash_profile`
   - Add these lines at the bottom of the file: 
   ```
   PATH_TO_SEGGER_JLINK="/opt/SEGGER/JLink"
   PATH_TO_SEGGER_RTOS_PLUGIN="/opt/SEGGER/JLink_V884/GDBServer"

   export PATH="$PATH:$PATH_TO_SEGGER_JLINK:$PATH_TO_SEGGER_RTOS_PLUGIN"``` 

8. \[🐧WSL\] Clone this repository into the WSL filesystem. This is important for performance during compilation.

   - `git clone --recursive https://github.com/BrownSpaceEngineering/PVDXosV2.git`
   - If you already cloned without `--recursive`, run `git submodule update --init --recursive`. The build
     needs the ADCS library (`src/libraries/adcs`) and the CMSIS-DSP submodule nested inside it.

9. (Optional) Configure VSCode to use clang-format for formatting:

   - Install the `clang-format` extension in VSCode.
   - In VSCode properties, set the default formatter to `clang-format`.
   - Enable 'format on save' in the settings.
   - Set 'format on save mode' to 'modifications'.

### Mac/Linux (Geared towards Mac)

<!-- **Note:** Skip to step 5 if you have a Mac with an Intel processor.

 1. Edit the `~/.zshrc` file:
   - You can use `nano ~/.zshrc` to edit this file. Use `CTRL`+`X`, then `Y`, then `Enter` to quit and save.
   - Add these lines to the bottom of the file:
     ```bash
     alias arm="env /usr/bin/arch -arm64 /bin/zsh --login"
     alias intel="env /usr/bin/arch -x86_64 /bin/zsh --login"
     ```

2. Run `source ~/.zshrc`.
   - This should enable the `arm` and `intel` commands in your terminal. Test this out by running `intel` and checking that the result of running `arch` is `i386`. Then run `arm` and check that the result of `arch` is `arm64`.

3. Switch into an intel terminal by running the `intel` command you just created, and verify that the `arch` command returns `i386` -->

4. Install brew in the terminal by running the script at https://brew.sh/ and following the prompts
   - > **Note:** After the Brew installation is complete, it will prompt you to run two other commands. Remember to copy/paste them into the terminal and run these as well.

5. Install gdb:
   - `brew install gdb`

6. Download Arm Developer Tools:
   - Download & Install the .pkg from [here](<https://developer.arm.com/downloads/-/arm-gnu-toolchain-downloads#:~:text=macOS%20(Apple%20silicon)%20hosted%20cross%20toolchains>).
   - Make sure you're downloading for the right hardware.

7. Add the Arm Developer Tools to your path by adding the following line to the bottom of the `~/.zshrc` (or `~/.bash_profile`) file, similar to step 1
   - Add:
     ```bash
     export PATH="/Applications/ArmGNUToolchain/<VersionNumber>/arm-none-eabi/bin/:$PATH"
     ```
   - IMPORTANT: Remember to replace `<VersionNumber>` with the version number of the toolchain you downloaded. It should be something like '13.2.Rel1'

8. Install other build tools:
   - `brew install gnu-sed` (if on mac)
   - `brew install clang-format`

9. (Optional) Configure VSCode to use clang-format for formatting:
   - Install the `clang-format` extension in VSCode.
   - In VSCode properties, set the default formatter to `clang-format`.
   - Enable 'format on save' in the settings.
   - Set 'format on save mode' to 'modifications'.

---

## Building and Running:

> **Note:** If you're using a factory-new devboard that you've just unboxed, please follow [these instructions](#setting-up-a-brand-new-metro-m4-grand-central-devboard) first before continuing. If you've received a working devboard from another team member, you can continue.

### Windows

#### Pre-Build Setup: 

Some setup needs to be done when building for the first time. 

We need to pipe the USB connection to the J-link debugger into WSL

   1. In an administrator-level PowerShell, run `usbipd list`. The output should look like: 

   ```
   BUSID  VID:PID    DEVICE                                                        STATE
   1-1    1366:1020  J-Link                                                        Not shared
   2-1    af8b:85c3  MediaTek Bluetooth Adapter                                    Not shared
   5-1    83de:864a  Integrated Camera, Integrated IR Camera, APP Mode             Not shared
   ```
   2. In the same PowerShell, run `usbipd bind --busid <J-link busid>`. For example, if the output of
      list were as above, we would run `usbipd bind --busid 1-1` 
   3. And finally run `usbipd attach --wsl --busid <J-link busid>`. 
   
You should now be able to access the J-link over USB in WSL. You can verify this by running `lsusb` in your 
WSL terminal. The output should include a line like `Bus 001 Device 003: ID 1366:1020 SEGGER J-Link` 

#### Building. 

Before building, make sure you have completed all steps in the Pre-Build Setup. 

1. \[🪟WIN\] Attach your J-Link to WSL by running `usbipd attach --wsl --busid <J-link busid>` in an 
administrator-level PowerShell

2. \[🐧WSL\] In a WSL terminal, start a J-Link GDB server: 

   - `JLinkGDBServer -select USB=0 -device ATSAMD51P20A -endian little -if SWD -speed 4000 -noir -noLocalhostOnly -nologtofile -port 2331 -SWOPort 2332 -TelnetPort 2333`

3. \[🐧WSL\] In a separate WSL terminal, run `make clean all` to delete the previous executable and compile a new version. 

4. \[🐧WSL\] In the same terminal as step 3, connect to the GDB server by running `make connect`. 

   The code will automatically pause at the top of the 'main' function. Set any breakpoints you need, and then continue running the program with 'c'. 


### Mac/Linux

1. **Start the SEGGER GDB Server:**

   - run `JLinkGDBServer` from the SEGGER folder containing all the J-Link tools.
   - Before clicking 'OK', make sure the target is set to `ATSAMD51P20A`, and the interface is set to `SWD`
   - WINDOWS/WSL ONLY: The "Localhost Only" checkbox must be unchecked.
   - Ensure the J-Link server is on port 2331 for GDB connections.

2. **Build, Connect and Run:**
   - Use `make clean all connect` to build the project, connect to the board and auto-flash/run the program. If you just want to connect without re-building, run `make connect`. If you just wish to build, run `make clean all`.
   - The code will automatically pause at the top of the 'main' function. Set any breakpoints you need, and then continue running the program with 'c'
   - Log output can be viewed by running `python3 scripts/rtt_logs.py` in a separate terminal window. This will also record logs to the `/logs` folder.
   - If the script fails to run, you may need to install 'pylink-square' (`pip install pylink-square`)


## Build Options

There are 3 build types. Each one rebuilds the bootloader and creates `flash.bin`, which you then flash with `make connect`.

| Command | Build type | Use |
| --- | --- | --- |
| `make` or `make dev` | Development (default) | Day-to-day work and debugging |
| `make release` | Release | The image that flies |
| `make test` | Unit test | Running the firmware tests in `src/tests/` |

- **Dev (`make` / `make dev`)** compiles with `-DDEVBUILD`, has logs and is `-Os` (every build type is; `ASF/gcc/Makefile` sets it)
- **Release (`make release`)** compiles with `-DRELEASE` and always does a clean build first, cosmic monkey is disabled, and logging is disabled.
- **Test (`make test`)** compiles with `-DUNITTEST -DDEVBUILD`. Before FreeRTOS starts, `main` calls `tests_run()`, which prints `[TEST]` lines and a final `test results: passed/total` line over RTT. 
-
  By default every test is built. To build only some tests, list them in `TESTS` (names aren't case-sensitive):

  ```bash
  make test TESTS="spp cfdp"   # builds only the SPP and CFDP tests
  ```

  Each name becomes a `-DTEST_<NAME>` flag. For example, some tests to choose from are `SPP`, `LINALG`, `CFDP` and `USLP`. When adding a new test, wrap it in `#ifdef TEST_<NAME>` and add its name to `TEST_NAMES` in `src/Makefile` and to the default list in `src/tests/test.h`.

> **Note:** The bootloader copies PVDXos into the SAMD51's 256 KB of RAM and runs it from there, so the build fails if the image doesn't fit. If a test build is too big, use `TESTS` to build fewer tests.

> **Note:** If you for some reason need to build the OS with the old pin-config for use with the old Grand Central devboard, rename the `ASF_grand_central` dir to `ASF` after first temporarily name the normal `ASF` dir to something else (maybe `ASF_new`), but never commit/push any name changes to main.

## Before flight: clearing the burn record

The burn sequence (`src/burn/burn.c`) keeps its progress (boot count, the mission clock since leaving the ISS, attempts
made, whether the 30 h burn ran) in a record in MRAM (`MRAM_REGION_BURN_RECORD`). It sits outside the golden copies, so reflashing never
resets it, and J-Link can't reach MRAM. Builds without `BURN_SEQUENCE` (`src/globals.h`) skip the burn
sequence and leave the record alone, but anything left there by an armed or older build would make the flight build skip
the deploy wait or some of the burn attempts. So, last thing before flight:

1. Build the wipe with `make release WIPE_BURN_RECORD=1` (or `make dev WIPE_BURN_RECORD=1`) and flash it with
   `make flash_to_mram`. It has to become the golden copy: the bootloader rewrites any flash block that differs from
   MRAM, so with `flash.jlink` the old image would run instead. In the RTT log, confirm
   `[+] Wipe: burn record wiped on all 3 MRAM chips`. A `[!] Wipe: MRAM<n> NOT wiped` line means stop and find out why:
   a record left on one chip is copied back to the others.
2. Build the flight image (`make release`, with `BURN_SEQUENCE` defined and every `BEFORE-FLIGHT` step
   done) and flash it with `make flash_to_mram`. Don't reset or power off until the bootloader has finished copying it
   into MRAM: `tools/mram_refresh.sh status` shows the progress and the request cleared at the end.
3. Confirm the flight build's boot line shows a fresh record:
   `[+] Boot 1; 0 s since leaving the ISS; 0 of 4 burn attempts done (last at 0 s); 30 h burn not done`.
4. Power off promptly. The mission clock saves its progress every minute (`BURN_RECORD_SAVE_PERIOD_S`), so each minute
   the flight build runs takes a minute off its waits in orbit (30 minutes before the first attempt if the packs are
   charged, 4 hours if not). If it ran for long, start again from step 1.

## Setting Up a Brand New Metro M4 Grand Central Devboard

The Grand Central runs on an Atmel SAMD51P20A, which has a `BOOTPROT` fuse protecting the flash area of the bootloader. If you have a factory-new board, you will need to clear the `BOOTPROT` fuse to allow your J-Link to flash code onto the board.

1. Install and open [Microchip Studio](https://www.microchip.com/en-us/tools-resources/develop/microchip-studio).
   > **Note:** Microchip Studio only supports Windows, so you might have to use a friend's computer for this, or in the worst case, install a Windows VM.
2. Connect your M4 Grand Central and J-Link to your computer via USB (and make sure they're connected to each other).
3. In Microchip Studio, go to `Tools > Device Programming`.
   - In the dialog that opens, select `Tool > J-Link`, `Device > ATSAMD51P20`, and `Interface > SWD`. Click `Apply`.
   - Click `Read`. The empty fields for _'Device Signature'_ and _'Target Voltage'_ will populate.
4. In the same 'Device Programming' window, select `Fuses`.
   - Change the value of `USER_WORD_0.NVMCTRL_BOOTPROT` to `0x0F` or `0 kbytes` (whichever shows up).
   - At the bottom of the window, click `Program` and then `Verify` to make sure the fuse has been set correctly.

That should be it. The J-Link GDB Server should now work as expected. Congrats on setting up your brand-new devboard!

---

## Adding a New File to the Project

> **Note:** This does not apply to .h files (although, you should still follow step 1)

1. Take 30 full seconds to think about the scope and name of this file:
   - Does the name encompass everything the file _could end up_ doing?
   - Is there a distinct logical separation between the role of this file and any other files?
   - Does it follow existing naming conventions (within the folder, and within the project)?
   - Does it belong in the folder you are adding it to? Will the file _always_ be doing things within this category?

2. Modify the `Makefile` to add the new file to the list of objects to be compiled:
   - Add the file's name to the OBJS list, with the .o extension instead of .c
   - If the file is in a new folder, add the newly created folder to the EXTRA_VPATH list as well

3. If anything gives you trouble, run a quick `make clean` to clear out any old object files

---

## How to Update the ASF Library:

1. Go to [Atmel Start](https://start.atmel.com/) and use the `atmel_start_config.atstart` file in the root of this repository to import the project.
2. Make any desired changes.
3. Export the project with the Makefile box checked, and the name ASF.
4. Place the `ASF.atzip` file in the PVDX-SAMD-PinConfig submodule folder
5. To update the ASF library, run `cd src` and then `make update_asf`. This will completely wipe the ASF folder, so be careful!
   - Because of this, you should not put anything in the ASF folder that is not autogenerated by Atmel Start.
6. Ideally, there should be nothing to be done after `make update_asf` completes. Make sure you return to the top level of the project before trying to rebuild it.
7. If you intend to move a change into main, make sure to push your changes to the PVDX-SAMD-PinConfig
   submodule first and update the README.md, so that everyone can keep a consistent base pinconfig on main! - run `git submodule update --init --recursive` to set up the submodule within this repo - If you intend to do long-term work with a different config, consider creating a branch off the submodule.

## Building Docs

- Make sure you have Doxygen installed on your system (see instructions for installing with a package manager):

```bash
# macOS
brew install doxygen

# fedora
sudo dnf install doxygen

# debian/ubuntu
sudo apt install doxygen
```

- [Manual Doxygen download](https://www.doxygen.nl/download.html)
- Build the docs with doxygen:

```bash
doxygen Doxyfile
```

- Download the `Live Server` extension on VSCode
  - Open the `build-docs/html/index.html` file by right clicking -> `Open with Live Server`
  - A tab in your browser will open with the full docs page

# Acknowledgements

Many thanks to Daniel Martenson, whose [EmbeddedLapack](https://github.com/DanielMartensson/EmbeddedLapack)
and [CControl](https://github.com/DanielMartensson/CControl) projects
were the basis for the linear algebra subroutines used to implement
our ADCS systems.
