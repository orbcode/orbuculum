[![Build Linux binaries](https://github.com/orbcode/orbuculum/actions/workflows/build-linux.yml/badge.svg)](https://github.com/orbcode/orbuculum/actions/workflows/build-linux.yml)
[![Build Windows binaries](https://github.com/orbcode/orbuculum/actions/workflows/build-windows.yml/badge.svg)](https://github.com/orbcode/orbuculum/actions/workflows/build-windows.yml)
[![Build OSX binaries](https://github.com/orbcode/orbuculum/actions/workflows/build-osx.yml/badge.svg)](https://github.com/orbcode/orbuculum/actions/workflows/build-osx.yml)
[![Discord](https://img.shields.io/discord/613131135903596547?logo=discord)](https://discord.gg/P7FYThy)

![Screenshot](https://raw.githubusercontent.com/orbcode/orbuculum/main/Docs/title.png)

# Orbuculum

Orbuculum is a set of tools for decoding and presenting the data that comes out of the trace pins of a Cortex-M
processor. It runs on Linux, OSX, FreeBSD and Windows.

An Orbuculum is a Crystal Ball, used for seeing things that would be otherwise invisible. It is a nodding reference to
(the) Black Magic (debug probe).

| To do this                                   | Go to                                             |
|----------------------------------------------|---------------------------------------------------|
| Find out what the suite is and what is in it | [1. What it is](#1-what-it-is)                    |
| Get the tools onto a machine                 | [3. Installing](#3-installing)                    |
| Make a target produce trace                  | [4. Configuring the target](#4-configuring-the-target) |
| Get trace flowing for the first time         | [5. Running orbuculum](#5-running-orbuculum)      |
| Look up the options of one tool              | [6. The tools](#6-the-tools)                      |
| See worked examples                          | [7. Using trace in battle](#7-using-trace-in-battle) |
| Check a change before it is sent in          | [10. Testing](#10-testing)                        |
| Look up an abbreviation                      | [12. Abbreviations](#12-abbreviations)            |

**Contents**

1. [What it is](#1-what-it-is)
2. [Background](#2-background)
3. [Installing](#3-installing)
4. [Configuring the target](#4-configuring-the-target)
5. [Running orbuculum](#5-running-orbuculum)
6. [The tools](#6-the-tools)
7. [Using trace in battle](#7-using-trace-in-battle)
8. [Other sources of trace](#8-other-sources-of-trace)
9. [Reliability and speed](#9-reliability-and-speed)
10. [Testing](#10-testing)
11. [Version and status](#11-version-and-status)
12. [Abbreviations](#12-abbreviations)

Interactive help is on the [Discord channel](https://discord.gg/P7FYThy). Walkthroughs of many uses of the suite are
at [Orbcode](https://www.orbcode.org), especially in the 'Data Feed' section. What has changed recently is in
[CHANGES.md](CHANGES.md).

**ORBTrace mini is available for debug and realtime tracing. Go to [Orbcode](https://www.orbcode.org) for more
information.**

---

# 1. What it is

A Cortex-M processor can report what it is doing through dedicated pins, while it runs and without being stopped.
Many kinds of data can come out of these pins; multiple channels of text messages, Program Counter samples,
exception entry and exit, and even full instruction trace. Processing these data gives a huge amount of insight into
what is really going on inside the processor.

The data leaves the target through a probe. `orbuculum` collects the data from the probe and serves it on the network,
and any number of client tools connect to it and each make something different of the same data.

```mermaid
flowchart LR
    T["Target<br/>(Cortex-M)"] -- "SWO or<br/>parallel trace" --> P["Probe<br/>(ORBTrace, BMP, J-Link, ...)"]
    P -- "USB or serial" --> O["orbuculum<br/>(the mux)"]
    F[("File or<br/>TCP source")] -.-> O
    O -- "orbflow, TCP 3402" --> S
    subgraph S["Clients from this suite"]
        direction TB
        C1["orbcat"]
        C2["orbtop"]
        C3["orbmortem"]
        C4["orbzmq, orblcd,<br/>orbstat, orbdump, ..."]
    end
    O -- "legacy, TCP 3443+" --> C5["Other clients"]
```

The tools are all mix-and-match according to what is being done. The current set is;

| Tool                       | What it does                                                                              |
|----------------------------|-------------------------------------------------------------------------------------------|
| [`orbuculum`](#5-running-orbuculum) | The mux. It talks to the probe and serves the data to any number of network clients. It is configured for the probe in use and then left running |
| [`orbcat`](#61-orbcat)     | A cat utility for ITM channel data                                                        |
| [`orbtop`](#62-orbtop)     | A top utility that shows where the target spends its time. It can also write files for gnuplot |
| [`orbmortem`](#63-orbmortem) | A post-mortem tool that shows the instructions executed up to the point that the target stopped |
| [`orbzmq`](#64-orbzmq)     | A ZeroMQ server for ITM data                                                              |
| [`orblcd`](#65-orblcd)     | An LCD panel emulator on the host                                                         |
| [`orbdump`](#66-orbdump)   | Dumps raw trace data to a file for later processing                                       |
| [`orbstat`](#67-orbstat-and-orbprofile) | Analysis and statistics, including KCacheGrind input files                   |
| [`orbprofile`](#67-orbstat-and-orbprofile) | Profiling from instruction trace. In development                          |
| [`orbtrace`](#68-orbtrace) | Configures ORBTrace probe hardware                                                        |

There is also Python support in the [pyorb](https://github.com/orbcode/pyorb) repository, and get-you-going example
applications for targets in the [orbmule](https://github.com/orbcode/orbmule) repository.

# 2. Background

This section explains the terms that the rest of the document uses. A reader who already has trace flowing can go
straight to [The tools](#6-the-tools).

## 2.1 Where the data comes from

There are two ways for trace to leave the target;

| Route          | Pins                         | Encoding                         | Demonstrated ITM rate (STM32F427) | Notes |
|----------------|------------------------------|----------------------------------|-----------------------------------|-------|
| SWO            | One. It is the pin that is TDO when the debug interface is in JTAG mode | Manchester (RZ) | About 4.3 MBytes/sec, at 48 Mbps on the wire | Autobauding. This is the one to use if the probe supports it |
| SWO            | The same one                 | UART (NRZ)                       | Much the same, at up to 62 Mbaud  | The rate from the target must match the rate that the probe expects |
| Parallel trace | TRACECLK and 1 to 4 data pins | Clocked by TRACECLK             | About 12.5 MBytes/sec, 4 bit, through ORBTrace | Needed for instruction trace, and so for [`orbmortem`](#63-orbmortem) |

These are not typos. Parallel trace really does run that fast with suitable hardware.

Whatever its source, the tools do not care whether the data came from SWO or parallel trace, in which encoding, or at
what speed. That is all the job of the probe and of `orbuculum`.

### Matching the speed of UART encoded SWO

With UART encoding the rate that comes out of the target _must_ match the rate that the probe expects;

| Probe              | Typical rate                              | How the rate is set                         |
|--------------------|-------------------------------------------|---------------------------------------------|
| BMP                | 2.25 Mbps                                 | `monitor traceswo <rate>` in the gdb session |
| USB TTL serial     | A little slower; 921600 baud is normally achievable | The `orbuculum` command line (`-a`) |
| SEGGER J-Link      | Faster, and the available rates appear to be quantised. It probably depends on the specific J-Link, and no experiments have been done to find the limits | By the J-Link |
| ORBTrace mini      | Anything from 125 Kbits/sec to 62 Mbits/sec | `orbtrace -a` (see [6.8](#68-orbtrace))   |

Manchester encoding needs no speed matching, and it continues to work if the clock speed of the target changes (for
example when it goes into a low power mode). This is a good thing, and it is the way that we normally use SWO for
the day-job. ORBTrace mini supports it at up to 48 Mbps.

## 2.2 Probes

`orbuculum` can collect trace from ten kinds of source;

| Source                                   | Notes                                                                    |
|------------------------------------------|--------------------------------------------------------------------------|
| ORBTrace mini                            | Version 1.4.0 or higher for orbflow support. Recommended                 |
| Black Magic Debug Probe (BMP)            | The default if nothing else is specified                                 |
| SEGGER J-Link                            |                                                                          |
| Generic USB TTL serial interfaces        |                                                                          |
| FTDI high speed serial interfaces        |                                                                          |
| OpenOCD                                  | See [8.1](#81-openocd)                                                   |
| PyOCD                                    | Add options such as `enable_swv: True` and `swv_system_clock: 32000000` to `pyocd.yml` |
| ECPIX-5 ECP5 breakout board              | Parallel trace. Support is for the original breakout board, the designs for which are in the orbtrace_hw repository. Support for the second one will be added when we get around to it (probably when we decide that we need USB3, which is unlikely to be for a while) |
| Anything that saves raw SWO data to a file | Read with `orbuculum -f`                                               |
| Anything that offers SWO on a TCP port   | Read with `orbuculum -s`                                                 |

For 'normal' users we highly recommend the ORBTrace mini probe for the best experience. That is not particularly to
make money (the designs are in the orbtrace_hw repository, and anyone is free to build their own) but because that
hardware has been tuned for the job. Getting an ORBTrace is a way to participate in the project. It is not a product
yet, although it does work remarkably well.

## 2.3 The TPIU

The Trace Port Interface Unit (TPIU) in the target can wrap the trace in frames, which lets several streams share the
pins. By convention stream 1 is ITM and stream 2 is ETM. The framing adds overhead, but it gives better
synchronisation if there is corruption on the link.

| Route          | Is TPIU framing used?                                                                      |
|----------------|--------------------------------------------------------------------------------------------|
| SWO            | Optional. It can be used or bypassed                                                       |
| Parallel trace | Mandatory, and it must be removed somewhere in the system; either by the probe or by `orbuculum` |

Who removes the framing depends on the probe;

| Probe                          | What is needed                                                             |
|--------------------------------|----------------------------------------------------------------------------|
| ORBTrace mini 1.4.0 or higher  | Nothing. The probe removes the framing and every stream is passed through under its own tag. `-T` and `-t` are not needed, and `-T` gives a warning |
| Anything else                  | Give `orbuculum` the `-T` option if the target has TPIU framing on, and `-t` to say which streams go to the legacy ports |

Note that if `-T` is left off, and the ITM decoder sees TPIU synchronisation in the data, it complains. This is
deliberate, after I spent two days trying to find an obscure bug because I had left the `-T` option off.

Individual clients cannot remove TPIU framing. That was a fringe requirement, which can still be met by passing the
data through `orbuculum` first, and the clients are simpler and smaller without it.

## 2.4 Orbflow and the legacy protocol

`orbuculum` serves the data in two protocols at once;

| Protocol       | Default port     | What it carries                                                             |
|----------------|------------------|-----------------------------------------------------------------------------|
| Orbflow (OFLOW) | TCP 3402        | Every stream at once, each under its own 'tag'. Sequenced, COBS encoded messages with defined boundaries, with the redundant data removed. It can also carry other information from the probe, such as timestamps, voltages and currents |
| Legacy         | TCP 3443 upwards | Exactly what flows from the target, one stream on each port. With `-t 1,2` stream 1 is on 3443 and stream 2 is on 3444 |

```mermaid
flowchart LR
    P["Probe"] --> O["orbuculum"]
    O -- "3402: orbflow<br/>tag 1 = ITM, tag 2 = ETM, ..." --> A["Clients from this suite"]
    O -- "3443: legacy, first stream of -t" --> B["Legacy client"]
    O -- "3444: legacy, second stream of -t" --> D["Legacy client"]
```

The legacy protocol passes everything through, which is wasteful because a fair few of the messages are 'nothing to
see here'. Removing the TPIU framing in the probe saves a huge amount of bandwidth, and moving to tags lets other
information be carried as well. That is why the change was made.

All of this is mostly transparent to the user;

* The clients in this suite use orbflow automatically when they connect to `orbuculum`.
* With an ORBTrace mini of version 1.4.0 or higher, orbflow is also used from the probe to `orbuculum`, and the
  messages are made in the probe itself. With anything older the system falls back to the legacy protocol.
* Clients that only know the legacy protocol connect to TCP 3443 as they always did. A hybrid arrangement, where some
  clients use legacy and some use orbflow, is no problem.
* Some debug drivers (for example OpenOCD and PyOCD) can themselves provide an orbuculum-compatible legacy interface
  on TCP 3443, to which the clients can connect directly without the mux. These only appear to support ITM at the
  moment.

Note that by default only stream 1 (ITM) is sent to the legacy ports; `-t` adds more. Do not leave the first number
out of `-t` if only the second stream is wanted. That does not end well.

As might be imagined, this can quickly become complex, so please shout if any edge case does not seem to work
correctly.

# 3. Installing

## 3.1 Ready-made binaries

Recent binaries for each platform are available as build artefacts from the GitHub Actions that we run for Continuous
Integration; go to the 'Actions' menu on GitHub and take the artefacts from the latest build. That is not the preferred
method, but it is a quick-and-dirty solution.

## 3.2 Building

The build is the same on every platform, once the dependencies are installed;

```
>meson setup build
>ninja -C build
```

What has to be installed first depends on the platform;

| Platform | Command that installs the dependencies                                                    | See also |
|----------|-------------------------------------------------------------------------------------------|----------|
| Linux (Debian 12) | `sudo apt-get install libusb-1.0-0-dev cmake pkg-config libczmq5-dev ncurses-dev libelf-dev libsdl2-dev libzstd-dev libcapstone-dev` | [3.3](#33-notes-for-linux) |
| OSX      | `brew install libusb zmq sdl2 libelf`                                                     | [3.4](#34-notes-for-osx) |
| FreeBSD  | `pkg install capstone libzmq3 ncurses libelf ninja meson`                                 | [3.5](#35-notes-for-freebsd) |
| Windows (MSys2/UCRT64) | `pacman -S mingw-w64-ucrt-x86_64-meson mingw-w64-ucrt-x86_64-SDL2 ninja mingw-w64-ucrt-x86_64-libusb mingw-w64-ucrt-x86_64-libelf mingw-w64-ucrt-x86_64-toolchain mingw-w64-ucrt-x86_64-zeromq git` | [3.6](#36-notes-for-windows) |

Notes that apply to every platform;

* The install path defaults to `/usr/local`. To change it, pass the path to meson, for example
  `meson setup --prefix=/usr build`. (We have had some feedback that Arch does not find libraries under
  `/usr/local/lib`, for example.)
* The paths to the libusb files may need to be changed, depending on how well the build environment is set up.
* Some releases of Ubuntu come with a pretty old version of meson. If there are errors, install a more recent one
  with pip.

## 3.3 Notes for Linux

A udev rules file is included as `Support/60-orbcode.rules`. The default installation puts it in either
`/usr/local/lib/udev/rules.d` or `/usr/lib/udev/rules.d`. It can be installed to `/etc/udev/rules.d` by hand if that
is preferred.

## 3.4 Notes for OSX

On an Intel Mac, set these before the build;

```
export LDFLAGS="-L/usr/local/opt/binutils/lib"
export CPPFLAGS="-I/usr/local/opt/binutils/include"
```

> **Warning:** On an Apple Silicon Mac do not set these. The Apple binutils must be used there. With the Homebrew
> (x86) binutils there are linker errors.

There are also notes from Gasman2014 about building on an M1 Mac under
[Issue #63](https://github.com/orbcode/orbuculum/issues/63).

## 3.5 Notes for FreeBSD

The permissions of the device in `/dev/usb` have to be altered (run `usbconfig` to find the numbers). This could be
automated with a `devd` file.

## 3.6 Notes for Windows

MinGW-w64 from MSys2, in its UCRT64 environment, is the recommended environment for building the Windows
distribution. The older MINGW64 (msvcrt) environment no longer carries `zeromq` or `libelf`. The easiest way to get a
proper one is to use [Chocolatey](https://community.chocolatey.org/packages/msys2). Ada and Fortran are not needed
from the toolchain package.

To get a single folder with Orbuculum and its MinGW dependencies, which can be moved to another machine or used
outside the MSys2 shell, the steps are;

1. Build as in [3.2](#32-building).
2. Run `meson configure build --prefix A:/`
3. Run `meson install -C ./build --destdir ./install --strip`

The result is in `build/install`. `--prefix A:/` works around the way that meson constructs the install directory;
without it a deeply nested path is generated in place of the clean `build/install`.

### Debugging and tracing at the same time through ORBTrace

> **Warning:** With the standard libusb, any tool that uses libusb to reach CMSIS-DAP (`orbuculum`, OpenOCD and
> others) claims the whole ORBTrace device for itself. While `orbuculum` is running OpenOCD cannot find the debug
> probe, for example. See libusb [issue 1177](https://github.com/libusb/libusb/issues/1177) and
> [pull request 1181](https://github.com/libusb/libusb/pull/1181).

Some debug software can fall back to the HID interface of CMSIS-DAP, but that is much slower than the 'proper' USB
bulk interface.

To ease the pain, the
[Windows distribution built on GitHub](https://github.com/orbcode/orbuculum/actions/workflows/build-windows.yml?query=branch%3Amain)
is built with a patched libusb, so that `orbuculum` itself is not hostile to other applications. Hopefully that
situation is only temporary. The debug application needs the patched libusb as well, and there are two ways to give
it one;

| Approach | Effort | How well it works |
|----------|--------|-------------------|
| Rebuild the application with the [patched libusb](https://github.com/Novakov/libusb/tree/winusb-lazy-create-file) | Harder | The greatest chance of success |
| Replace the `libusb-1.0.dll` that comes with the application with the one from the Orbuculum distribution | Easier | Works for PyOCD (replace the file in `<venv>/Lib/site-packages/libusb_package`). Does not work for xPack OpenOCD, because of the way that `libftdi.dll` is built |

Please report both successes (which improve the chances of the patch being merged into upstream libusb) and failures
(so that we can identify and fix issues that the patch introduces).

# 4. Configuring the target

The target has to be configured to output SWO or parallel trace. There are two ways to do it;

| Way            | For                                                          | Against                    |
|----------------|--------------------------------------------------------------|----------------------------|
| From gdb       | Flexible. The program does not have to change for facilities such as `orbtop` to be used | A bit clunky |
| From the program | Suits more invasive tracing, or logging that is always on  | The program has to change  |

Obviously, textual output has to be generated by the program whichever way is chosen.

## 4.1 From gdb

`Support/gdbtrace.init` is a set of gdb macros for setting up trace. To see what is in it, read it into a gdb session
with `source gdbtrace.init` and type `help orbuculum`. Each macro has help for its parameters too (for example
`help enableSTM32SWO`). Full details of the registers behind these macros are available from
[Arm](https://static.docs.arm.com/ddi0403/e/DDI0403E_B_armv7m_arm.pdf).

The macros are normally called from a local `.gdbinit` file. There are examples in `Support/gdbinits`, and the
[orbmule](https://github.com/orbcode/orbmule) repository has `gdbinit` scripts for OpenOCD, PyOCD and the Black Magic
Debug Application.

A configuration has four parts;

**1. Connect to the target and load the program**

    source Support/gdbtrace.init
    target extended-remote /dev/ttyACM0
    monitor swdp_scan
    file ofiles/firmware.elf
    attach 1
    set mem inaccessible-by-default off
    set print pretty
    load
    start

**2. Switch on the trace pins.** This is the part that depends on the route and on the probe. Use one of these;

| Route and probe                          | Commands                                                                     |
|------------------------------------------|------------------------------------------------------------------------------|
| SWO, STM32F1 target, Bluepill as probe   | `enableSTM32SWO`<br/>`monitor traceswo 2250000`<br/>`prepareSWO SystemCoreClock 2250000 1 0` |
| SWO, STM32F1 target, genuine BMP         | `enableSTM32SWO`<br/>`monitor traceswo`<br/>`prepareSWO SystemCoreClock 200000 0 1` |
| SWO, STM32F4 target                      | As above, with `enableSTM32SWO 4` in place of `enableSTM32SWO`              |
| Parallel trace through ORBTrace, STM32   | `enableSTM32TRACE`                                                           |

> **Warning:** For parallel trace the width set on the target must be the same as the width that the probe is
> configured for. It defaults to four bits.

**3. Configure the Data Watchpoint and Trace unit (DWT)**

    dwtSamplePC 1
    dwtSyncTap 3
    dwtPostTap 1
    dwtPostInit 1
    dwtPostReset 15
    dwtCycEna 1

**4. Enable the Instrumentation Trace Macrocell (ITM)**, enable its channels, and make them accessible to user level
code

    ITMId 1
    ITMGTSFreq 3
    ITMTSPrescale 3
    ITMTXEna 1
    ITMSYNCEna 1
    ITMEna 1
    ITMTER 0 0xFFFFFFFF
    ITMTPR 0xFFFFFFFF

For instruction trace, which [`orbmortem`](#63-orbmortem) needs, also run `startETM`. The `describeETM` command
reports what kind of ETM the target has.

## 4.2 From the program

The trace components can also be configured directly by code that runs on the target. The CMSIS-compatible headers
that many chip vendors provide include all of the type definitions and constants that are needed. They are not the
most straightforward, so it may be easier to use the [libtrace](https://orbcode.github.io/libtrace/) library that
novakov has created.

# 5. Running orbuculum

## 5.1 Getting started

Steps are;

1. Connect the probe to the target and to the host.
2. Start the mux, for example with `orbuculum --monitor 1000`. With no source given on the command line the input is
   taken from a Black Magic Probe, or from an ORBTrace mini if one is found.
3. Start the target producing trace (see [4. Configuring the target](#4-configuring-the-target)). `orbuculum` does
   _not_ need gdb to be running, but a gdb session may be needed to start the output. BMP needs `traceswo` to be
   turned on before it captures data from the SWO pin, for example.
4. Start any client, for example `orbcat -c 0,"%c"`. Clients can be started and stopped at will.

In step 2, `--monitor 1000` reports on the state of the link once every 1000 ms. If more than one probe is found
then `orbuculum` offers a choice between them. To avoid the choice, give any unique part of the serial number of the
probe with `-n`.

`orbuculum` is specifically designed to be 'hardy' to the probe and the target being disconnected and restarted
(as happens in the real world). In general the other programs in the suite stay alive while `orbuculum` itself is
available. The intention is to give useful information whenever it can be obtained.

## 5.2 Setting the probe up automatically

`orbuculum` can call [`orbtrace`](#68-orbtrace) each time that a probe connects, which means that the probe is set
up again if it is disconnected at any time. For example, to select Manchester SWO and supply the target with 3.3 V
from an ORBTrace mini;

```
$ orbuculum --monitor 1000 --orbtrace '-T m -p vtref,3.3 -e vtref,on'
```

The text given to `--orbtrace` is passed to `orbtrace` as its command line, so the options are those of
[`orbtrace`](#68-orbtrace).

## 5.3 Clients that cannot keep up

Clients need to keep up with the flow of data. What happens to one that does not depends on the source;

| Source   | What happens to a slow client                                                                    |
|----------|--------------------------------------------------------------------------------------------------|
| A probe  | It is disconnected. It is then free to connect again                                             |
| A file   | The whole flow is slowed down until the client catches up, and no client loses data              |

The easiest way to see the second case is to pause a client (`CTRL-Z` on an `orbcat` session) while `orbuculum` reads
from a file. The data transfer goes to zero. When the client is restarted (`fg`) it carries on from where it left
off.

The practical limit on the number of clients is set by the speed of the host machine, but there is nothing to stop
another machine on the local network being used as well.

## 5.4 Options

| Option                    | Argument           | Meaning                                                        |
|---------------------------|--------------------|----------------------------------------------------------------|
| `-a`, `--serial-speed`    | speed              | Use a serial port, at this speed                               |
| `-E`, `--eof`             |                    | When reading from a file, terminate at the end of the file     |
| `-f`, `--input-file`      | filename           | Take input from a file and not from a device                   |
| `-h`, `--help`            |                    | Brief help                                                     |
| `-l`, `--listen-port`     | port               | Port for incoming orbflow connections (default 3402). The legacy ports always start 41 above it (3443 by default) |
| `-m`, `--monitor`         | interval           | Report on the state of the link every this many milliseconds, 500 at least. If a rate is given with `-a`, and is more than 100 bps, the percentage occupancy of the link is reported as well |
| `-M`, `--no-colour`       |                    | Suppress colour in the output                                  |
| `-n`, `--serial-number`   | serial             | Any unambiguous part of the serial number of the ORBTrace or BMP to connect to. Ignored for other probes |
| `-o`, `--output-file`     | filename           | Record the trace data locally. These are the unaltered data from the source, with a 16 byte magic header. Useful for replay and for testing other tools |
| `-O`, `--orbtrace`        | "options"          | Run `orbtrace` with these options each time a probe connects (see [5.2](#52-setting-the-probe-up-automatically)) |
| `-p`, `--serial-port`     | port               | Serial port to use. If it is not given the default is a Black Magic Probe |
| `-P`, `--pace`            | microseconds       | Delay between blocks of data sent to clients. Used when the source is a file, ignored otherwise |
| `-s`, `--server`          | address:port       | Take input from a TCP source                                   |
| `-T`, `--tpiu`            |                    | Remove TPIU framing from the incoming data (see [2.3](#23-the-tpiu)) |
| `-t`, `--tag`             | stream,stream,...  | Streams to decode and send to the legacy ports (default 1). See [2.4](#24-orbflow-and-the-legacy-protocol) |
| `-v`, `--verbose`         | level              | 0 (errors) to 3 (debug)                                        |
| `-V`, `--version`         |                    | Print the version and the connected USB devices, and exit      |

# 6. The tools

Every tool reports its options with `-h`. These options mean the same thing in every client that has them, and are
not repeated in the tables below;

| Option                    | Argument     | Meaning                                                              |
|---------------------------|--------------|----------------------------------------------------------------------|
| `-f`, `--input-file`      | filename     | Take input from a file                                               |
| `-h`, `--help`            |              | Brief help                                                           |
| `-M`, `--no-colour`       |              | Suppress colour in the output                                        |
| `-n`, `--itm-sync`        |              | Enforce the synchronisation requirement for ITM (the ITM has to issue syncs) |
| `-p`, `--protocol`        | protocol     | Protocol to communicate with; `OFLOW` (the default) or `ITM` (`ETM` for `orbmortem` and `orbprofile`). It must be given if `-s` is |
| `-s`, `--server`          | server:port  | Where to connect to. The default is the `orbuculum` mux on this machine. If the port is left off it is 3402 for `OFLOW`, 3443 for `ITM` and 3444 for `ETM` |
| `-t`, `--tag`             | number       | Orbflow tag to decode. Normally 1, which is ITM (2, which is ETM, for `orbmortem` and `orbprofile`) |
| `-v`, `--verbose`         | level        | 0 (errors) to 3 (debug)                                              |
| `-V`, `--version`         |              | Print the version and exit                                           |

`-s` connects a client directly to any source that exports clean trace data on a TCP port, with no mux in the way;
`-s localhost:2332 -p ITM` for a SEGGER J-Link, for example.

> **Warning:** `-p` must be given whenever `-s` is. A client cannot know what is at the other end of a server that it
> has been pointed at, so it stops with an error and does not guess.

## 6.1 orbcat

`orbcat` writes the data from the ITM software and hardware channels to stdout, which makes it very useful as the
input to other programs. Any number of instances can run at the same time, and each decodes its own feed
independently. To replicate the data delivered over ITM channel 0;

```
$ orbcat -c 0,"%c"
```

Any number of `-c` options can be given, which combines the data from those channels into one stream.

| Option                 | Argument          | Meaning                                                           |
|------------------------|-------------------|-------------------------------------------------------------------|
| `-c`, `--channel`      | number,format     | Channel to add to the output, with printf formatting. Repeat for each channel |
| `-C`, `--cpufreq`      | frequency in kHz  | (Scaled) speed of the processor, for turning the timestamps from the target into time. With this set, `-T s` and `-T t` give milliseconds and thousandths of a millisecond, provided that the target generates timestamps |
| `-E`, `--eof`          |                   | Terminate when the file or socket ends, and do not wait for more  |
| `-g`, `--trigger`      | character         | Character that triggers a timestamp (default newline). It is removed from the output and replaced with a newline and a timestamp in the form set by `-T`. Control characters such as `\n` and `\t` can be given |
| `-T`, `--timestamp`    | a, r, d, s or t   | Add a timestamp; absolute, relative (to the start of the session), delta, system timestamp, or system timestamp delta. The timestamp is taken when the first character after the trigger arrives, so a long line is stamped with when it started |
| `-x`, `--exceptions`   |                   | Include exception information in the output, in time order        |

> **Warning:** There must be no spaces inside the argument of `-c`. A space is taken as the start of a new option,
> which generally does not end up doing what was wanted.

Notes on timestamps;

* The frequency given to `-C` has to be scaled by the prescaler set in the ITM Control Register (/1, /4, /16 or /64).
* The system timestamps (`s` and `t`) come from the target, and read as zero unless it generates timestamps.
* The accuracy of `a`, `r` and `d` depends on the host.

## 6.2 orbtop

`orbtop` samples the Program Counter to show where the program spends its time. By default it updates once a second.
Samples that fall inside a function are totalled for that function, and samples that match nothing are reported as
'Unknown'. It always needs the ELF file, which is where the symbols come from;

```
$ orbtop -e ~/Develop/STM32F103-skel/ofiles/firmware.elf
```

As with `orbcat` any number of instances can run at once, which can be useful for sampling over different time
horizons. How to set the target up for it, and what the output looks like, is in
[7.3](#73-finding-where-the-time-goes).

| Option                  | Argument      | Meaning                                                              |
|-------------------------|---------------|----------------------------------------------------------------------|
| `-c`, `--cut-after`     | number        | Cut the screen output after this many lines                          |
| `-d`, `--del-prefix`    | text          | Text to take off the front of filenames, for pretty printing         |
| `-D`, `--no-demangle`   |               | Switch off C++ symbol demangling                                     |
| `-e`, `--elf-file`      | filename      | ELF file for the program symbols. It is watched, and read again if it changes |
| `-E`, `--exceptions`    |               | Include exception (interrupt) measurements                           |
| `-g`, `--record-file`   | filename      | Append historic records to this file                                 |
| `-I`, `--interval`      | milliseconds  | Integration and display interval (default 1000)                      |
| `-j`, `--json-file`     | filename      | Output in JSON, to the file or to the screen if the name is `-`      |
| `-l`, `--agg-lines`     |               | Aggregate for each line and not for each function                    |
| `-o`, `--output-file`   | filename      | File for the live output that the graphs are made from               |
| `-O`, `--objdump-opts`  | options       | Options to pass directly to objdump                                  |
| `-P`, `--pace`          | microseconds  | Delay between blocks of data when reading from a file                |
| `-r`, `--routines`      | number        | Routines to record in the live file (default 8)                      |
| `-R`, `--report-files`  |               | Report filenames as part of the function discriminator               |
| `-x`, `--eof`           |               | When reading from a file, report and terminate at the end of it      |

The `OBJDUMP` environment variable names a non-standard objdump binary to use.

### Interrupt measurements

With `-E`, `orbtop` reports how many times each interrupt was called, its maximum nesting, how many 'execution ticks'
it was active for, and the spread of those;

```
 98.25%     1911 ** SLEEPING **
  0.25%        5 uart_xmitchars
  0.20%        4 up_serialin
  0.10%        2 up_doirq
  0.10%        2 up_interrupt
  0.10%        2 up_restoreusartint
  0.10%        2 uart_pollnotify
  0.10%        2 uart_write
  0.10%        2 nxsem_post
-----------------
 99.30%     1932 of 1945 Samples


 Ex |   Count  |  MaxD | TotalTicks  |  AveTicks  |  minTicks  |  maxTicks
----+----------+-------+-------------+------------+------------+------------
 11 |        1 |     1 |        263  |        263 |       263  |       263
 15 |      100 |     1 |      10208  |        102 |       100  |       210
 53 |      210 |     1 |      44752  |        213 |        97  |       479

[--TH] Interval = 1002ms / 7966664 (~7950 Ticks/ms)
```

The top half is the usual 'top' output. The bottom half is a table of the interrupts that were active in the
interval. The following are needed for it;

* `ITMTSPrescale` sets how many processor cycles there are to a tick.
* `dwtTraceException` and `ITMTSEna` have to be set.

> **Warning:** If the debug channel is over-full then these are the first data that the target discards, and the
> table cannot be trusted. A 'V' in the first column of the flags display shows that this has happened.

## 6.3 orbmortem

`orbmortem` keeps the most recent instruction trace in a buffer. When the target stops, it shows the instructions
that were executed up to that point, with their source.

The following are needed;

* A parallel trace source such as ORBTrace mini.
* The target configured to output instruction trace (`startETM`, see [4.1](#41-from-gdb)).
* The ELF file of the program.

What it decodes;

| Trace protocol | `-P`      | Tested                                                                           |
|----------------|-----------|----------------------------------------------------------------------------------|
| ETMv3.5        | `ETM3.5` (default) | Against captures from a Cortex-M4, generated traces and the Arm reference decoder. See [10. Testing](#10-testing) |
| ETMv4          | `ETM4`    | The same, with captures from a Cortex-M7                                         |
| MTB            | `MTB`     | No such tests. Contributions on solidifying it are welcome. MTB only makes sense from a file |

`orbmortem` assumes a Cortex-M target running Thumb code.

### In use

Once it is running there is an indication at the lower right of the screen that it is capturing data;

| Key or event                                  | What happens                                                         |
|-----------------------------------------------|----------------------------------------------------------------------|
| `H`                                           | Holds the capture and decodes whatever is in the buffer              |
| The trace stops (for example because the debugger has been entered) | It holds and decodes by itself, and shows the last instructions executed. This is the useful one |
| Arrow keys                                    | Move around the buffer, and dive into individual source files        |
| `?`                                           | A quick overview of the available commands                           |

It can also be used with no screen. A capture from a Cortex-M7 that has been recorded into a file is turned into a
report with;

```
$ orbmortem -P ETM4 -S 1 -e firmware.elf -f capture.oflow -E -o report.txt
```

### Options

| Option                  | Argument   | Meaning                                                                 |
|-------------------------|------------|-------------------------------------------------------------------------|
| `-A`, `--alt-addr-enc`  |            | Do not use the alternate address encoding (ETMv3.5 only). Select this if decodes do not seem to arrive correctly. `describeETM` in the debugger shows whether it is needed |
| `-b`, `--buffer-len`    | length     | Length of the post-mortem buffer in KBytes (default 32)                 |
| `-C`, `--editor-cmd`    | command    | Command line for an external editor, where `%f` is the filename and `%l` is the line |
| `-d`, `--del-prefix`    | text       | Text to take off the front of filenames                                 |
| `-D`, `--no-demangle`   |            | Switch off C++ symbol demangling                                        |
| `-e`, `--elf-file`      | filename   | ELF file for symbols and source                                         |
| `-E`, `--eof`           |            | When reading from a file, terminate at the end and do not wait for more |
| `-o`, `--output-file`   | filename   | No screen; decode the file given with `-f`, write the report here and exit |
| `-O`, `--objdump-opts`  | options    | Options to pass directly to objdump                                     |
| `-P`, `--trace-proto`   | protocol   | `ETM3.5` (default), `ETM4` or `MTB`                                     |
| `-S`, `--spec-depth`    | number     | Maximum speculation depth of an ETMv4 source, which is the value of its `TRCIDR8` register (default 0). It is needed if the source cancels trace that it has already sent, and is harmless if it does not. The Cortex-M7 that we test with reports 1 |
| `-W`, `--wfx-branch`    |            | WFI and WFE are traced as branches (ETMv4 sources with `TRCIDR2.WFXMODE` set) |

Reading from a file with `-f` is also how the contents of an Embedded Trace Buffer are decoded. The `OBJDUMP`
environment variable names a non-standard objdump binary to use.

Examples of `-C` are;

| Editor          | Option                       |
|-----------------|------------------------------|
| emacs           | `-C emacs "+%l %f"`          |
| codium / VSCode | `-C codium -g "%f:%l"`       |
| eclipse         | `-C eclipse "%f:%l"`         |

## 6.4 orbzmq

`orbzmq` publishes the data from the ITM software and hardware channels on a [ZeroMQ](https://zeromq.org/) PUBLISH
socket. Each message has two parts;

| Part    | Contents                                                                                      |
|---------|-----------------------------------------------------------------------------------------------|
| Topic   | The name given to the channel, which consumers can filter on                                  |
| Payload | For software channels the formatted or raw data. For hardware channels a predefined format    |

A typical command line is;

```
$ orbzmq -z tcp://*:3442 -c 0,text,%c -c 1,raw, -c 2,formatted,"Value: 0x%08X\n" -e AWP,OFS,PC -v 1
```

This binds a ZeroMQ socket to `tcp://*:3442` (all interfaces, TCP port 3442, which is also the default) and publishes
messages with the topics `text`, `raw`, `formatted`, `hweventAWP`, `hweventOFS` and `hweventPC`. A simple Python
client receives them like this;

```python
import zmq

ctx = zmq.Context()
sock = ctx.socket(zmq.SUB)
sock.connect('tcp://localhost:3442')
sock.setsockopt(zmq.SUBSCRIBE, b'raw')
sock.setsockopt(zmq.SUBSCRIBE, b'formatted')
sock.setsockopt(zmq.SUBSCRIBE, b'hwevent') # subscribe to all hwevents

while True:
    [topic, msg] = sock.recv_multipart()
    if topic == b'raw':
        decoded = int.from_bytes(msg, byteorder='little')
        print(f'Raw: 0x{decoded:08X}')
    elif topic == b'formatted':
        print(msg.decode('ascii'),end="")
    elif topic.startswith(b'hwevent'):
        print(f'HWEvent: {topic} Msg: {msg}')
```

| Option               | Argument            | Meaning                                                              |
|----------------------|---------------------|----------------------------------------------------------------------|
| `-c`, `--channel`    | number,name,format  | Channel to publish, with its topic name and format. Repeat for each channel |
| `-e`, `--hwevent`    | event,event,...     | Hardware events to publish                                           |
| `-E`, `--eof`        |                     | Terminate when the file or socket ends, and do not wait to reconnect |
| `-z`, `--zbind`      | url                 | ZeroMQ bind URL (default `tcp://*:3442`)                             |

The hardware events are;

| Name   | Event                  | Name   | Event                  |
|--------|------------------------|--------|------------------------|
| `all`  | All of them            | `TS`   | Timestamp              |
| `EXCP` | Exception entry / exit | `PC`   | PC sampling            |
| `DWT`  | DWT event              | `RWWT` | Read/write watchpoint  |
| `AWP`  | Access watchpoint      | `OFS`  | Data offset            |

## 6.5 orblcd

`orblcd` emulates an LCD panel on the host, which is useful for test and development. The target and the host
communicate over two ITM channels, with a protocol that is defined in `orblcd_protocol.h`. The same version of that
file has to be used by `orblcd` and by the target.

| Depth        | State                                                                                       |
|--------------|---------------------------------------------------------------------------------------------|
| 1 bit        | Well tested                                                                                 |
| 8 and 16 bit | Need a little more proving                                                                  |
| 24 / 32 bit  | Well tested. There is no functional difference between the two (there is no alpha channel, although it is trivial to add one) |

On the target, the steps are;

1. Tell the host the characteristics of the panel;

   ```
   ITM_Send32(LCD_COMMAND_CHANNEL,ORBLCD_OPEN_SCREEN(XSIZE*8,YSIZE*16,ORBLCD_DEPTH_1));
   ```

2. Stream the data to the host;

   ```
   ITM_Send32(LCD_DATA_CHANNEL,<data word>);
   ```

3. Send the command of step 1 again. The screen is not rendered at the host until the next `OPEN_SCREEN` message is
   received, so this same command renders whatever data have arrived.

Notes;

* For 1, 8 and 16 bit panels several pixels are encoded into one 32 bit word. Any pixels left over at the end of a
  line are discarded. If that does not suit, use the 24 / 32 bit mode.
* There is no limit on the amount of data that can be sent. The target is free to move around the virtual panel and
  update the contents anywhere (and new manipulation commands can be added to `orblcd_protocol.h`).
* Because the panel is described again for every frame, a host that connects late quickly establishes good
  communication with the target.

For a 1 bit example, see `vidout` in orbmule. For a 24 bit example, build the `lcd_demo` application with the orblcd
video device as its output;

```
make GRAPHIC_LIBRARY=ORBLCD
```

| Option               | Argument | Meaning                                                                        |
|----------------------|----------|--------------------------------------------------------------------------------|
| `-c`, `--channel`    | number   | First channel of the pair. It carries the display data, and the one after it carries the commands |
| `-S`, `--sbcolour`   | colour   | Colour for single bit renders. Ignored for other depths                         |
| `-w`, `--window`     | text     | Title for the output window                                                     |
| `-z`, `--size`       | scale    | Relative size of the output window (default 1.0)                                |

## 6.6 orbdump

`orbdump` writes the raw data to a file for later processing.

| Option                 | Argument      | Meaning                                                              |
|------------------------|---------------|----------------------------------------------------------------------|
| `-l`, `--length`       | milliseconds  | How long to record for, from the point that synchronisation is achieved (default 10000) |
| `-o`, `--output-file`  | filename      | File to write (default `/dev/stdout`)                                |
| `-w`, `--sync-write`   |               | Write synchronously to the file after every packet                   |

## 6.7 orbstat and orbprofile

`orbstat` makes call graphs and profiles from ITM data. `orbprofile` makes the same things from instruction trace.

> **Warning:** `orbprofile` is in development. It says so itself, when it is started.

| Option                  | Argument   | Tool        | Meaning                                                       |
|-------------------------|------------|-------------|---------------------------------------------------------------|
| `-A`, `--alt-addr-enc`  |            | `orbprofile` | Switch off alternate address decoding                        |
| `-d`, `--del-prefix`    | text       | Both        | Text to take off the front of filenames                       |
| `-D`, `--no-demangle`   |            | Both        | Switch off C++ symbol demangling                              |
| `-e`, `--elf-file`      | filename   | Both        | ELF file for symbols                                          |
| `-E`, `--eof`           |            | Both        | When reading from a file, terminate at the end                |
| `-g`, `--trace-chn`     | channel    | `orbstat`   | ITM channel for trace (default 30)                            |
| `-I`, `--interval`      | milliseconds | Both      | Time to sample for                                            |
| `-O`, `--objdump-opts`  | options    | Both        | Options to pass directly to objdump                           |
| `-P`, `--trace-proto`   | protocol   | `orbprofile` | `ETM35` (default) or `MTB`                                   |
| `-T`, `--all-truncate`  |            | Both        | Take the `-d` text off all references, which makes the output relative |
| `-y`, `--graph-file`    | filename   | Both        | dotty file for structured call graph output                   |
| `-z`, `--cache-file`    | filename   | Both        | Profile file for [KCacheGrind](https://github.com/KDE/kcachegrind) |

## 6.8 orbtrace

`orbtrace` configures an ORBTrace probe. It is normally called by `orbuculum`
(see [5.2](#52-setting-the-probe-up-automatically)), but it can be run by hand.

| Option                   | Argument     | Meaning                                                              |
|--------------------------|--------------|----------------------------------------------------------------------|
| `-a`, `--serial-speed`   | speed        | Speed to use when UART SWO is selected                               |
| `-e`, `--power`          | channel,on   | Enable or disable power. The channel is `vtref`, `vtpwr` or `all`    |
| `-l`, `--list`           |              | Show all of the ORBTrace devices attached to the system              |
| `-n`, `--serial-number`  | serial       | Any part of the serial number, to pick out one ORBTrace              |
| `-p`, `--voltage`        | channel,volts | Set a voltage. The channel is `vtref` or `vtpwr`                    |
| `-q`, `--query`          | channel      | Read voltage and current. The channel is `vtref`, `vtpwr` or `all`   |
| `-T`, `--trace-format`   | format       | Trace format, as below                                               |

| `-T`             | Format                                        |
|------------------|-----------------------------------------------|
| `1`, `2`, `4`    | Parallel trace of that many bits, with TPIU decode |
| `m`              | Manchester SWO                                |
| `u`              | UART SWO                                      |
| `M`              | Manchester SWO with TPIU                      |
| `U`              | UART SWO with TPIU                            |

# 7. Using trace in battle

Trace adds a number of powerful capabilities to the debug arsenal. Here are a few examples. Anyone with more to add
is asked to send us an email, or to look at [orbcode.org](https://orbcode.org).

## 7.1 Several debug channels at once

The easiest and most obvious use is to have several channels of debug output. The `ITM_SendChar` routine that CMSIS
provides only writes to channel 0, so a routine that writes to a given channel is needed. Something like;

    static __INLINE uint32_t ITM_SendCharOn (uint32_t channel, uint32_t ch)
    {
      if ((CoreDebug->DEMCR & CoreDebug_DEMCR_TRCENA_Msk)  &&      /* Trace enabled */
          (ITM->TCR & ITM_TCR_ITMENA_Msk)                  &&      /* ITM enabled */
          (ITM->TER & (1ul << channel)  )                    )     /* ITM Port enabled */
      {
        while (ITM->PORT[channel].u32 == 0);
        ITM->PORT[channel].u8 = (uint8_t) ch;
      }
      return (ch);
    }

Each channel is then read with its own `orbcat`;

```
$ orbcat -c 0,"%c"
$ orbcat -c 1,"%c"
```

This works perfectly for characters, but longer values can be written into the port as well. To report 32 bit
results from a calculation, for example, write to `ITM->PORT[channel].u32` and read the channel with something more
like `-c 4,"%d\n"`. There are example routines in the orbmule/examples/simple repository.

## 7.2 Mixing channels

One `orbcat` can merge several channels. To merge the text from channel 0 with the 32 bit values from channel 4;

```
$ orbcat -c 0,"%c" -c 4,"\nResult=%d\n"
```

Obviously the layout of the result depends entirely on the order in which the data arrive from the target, so it is
worth putting something into each channel to keep them distinct. A typical mechanism is to use commas, so that the
flows go into different columns of a CSV file.

Because every client decodes its own copy of the data, the same data can be presented in several ways at once; logged
to a file while also being plotted, for example. The source of `orbcat` or `orbtop` is a good base for a decoder of
one's own (and I would really appreciate a copy to fold into this suite too, please).

## 7.3 Finding where the time goes

[`orbtop`](#62-orbtop) turns the Program Counter samples into a list of what routines are running. This is essential
information for understanding what the target is actually doing, and it is addictive once it is available. Running
`orbtop` with the ELF file of the target is enough;

```
$ orbtop -e firmware.elf
```

By default it aggregates for each function. `-l` makes it aggregate for each line of the program, which is usually
too much information.

How many samples there are, and indeed whether there are any, is set by these gdb macros (see
[4.1](#41-from-gdb)). They can be set from the program too, but gdb is more flexible;

| Macro          | What it sets                                                                            |
|----------------|-----------------------------------------------------------------------------------------|
| `dwtSamplePC`  | Enables or disables Program Counter samples                                             |
| `dwtPostTap`   | The count rate of the sample interval counter; bit 6 or bit 10 of the main processor clock |
| `dwtPostInit`  | The initial value of the sample interval counter. This defines when the first sample is taken, which has to be pretty precise if it matters |
| `dwtPostReset` | The reload value of the sample interval counter. Higher values count more slowly        |
| `dwtCycEna`    | Enables the cycle counter, which switches the whole thing on. Not much happens without it |

`orbuculum` and `orbtop` do not have to be restarted to change these; `CTRL-C` in gdb, change, and continue.

How fast to sample is a trade-off;

| Setting, on a 72 MHz processor                              | Samples a second | Result                                 |
|-------------------------------------------------------------|------------------|----------------------------------------|
| `dwtPostTap 1`, `dwtPostReset 15` (the slowest)             | About 4000       | Useful information, but frequent and short routines can be missed |
| `dwtPostReset 1`                                            | 35200            | No overflows on a UART SWO link at 2.25 Mbps |
| Too fast for the link                                       |                  | The link floods, and other data such as channel output can be lost |

The rate should be varied until the results are consistent.

This is typical output, for a skeleton application based on FreeRTOS with USB serial (CDC) support. It is updated
once a second;

     97.90%     4308 ** Sleeping **
      1.25%       55 USB_LP_CAN1_RX0_IRQHandler
      0.20%        9 xTaskIncrementTick
      0.13%        6 Suspend
      0.09%        4 SysTick_Handler
      0.06%        3 Resume
      0.06%        3 __WFI
      0.04%        2 vTaskSwitchContext
      0.04%        2 TIM_Cmd
      0.02%        1 prvAddCurrentTaskToDelayedList
      0.02%        1 xTaskResumeAll
      0.02%        1 vTaskDelay
      0.02%        1 PendSV_Handler
      0.02%        1 __ISB
      0.02%        1 taskIn
      0.02%        1 statsGetRTVal
      0.02%        1 taskOut
    -----------------
                4400 Samples

`orbtop` can also make graphs, with the gnuplot support in `Support/orbplot`. Start `orbtop` with `-o <filename>` to
write the data, and run `Support/orbplot/orbtop_plot` to make the graphs. By default it makes PDF graphs once a
second, which is easily changed.

## 7.4 Dogfood

We pointed `orbtop` at a Black Magic Probe (running on a 72 MHz STM32F103C8), with and without it carrying UART SWO
at 2.25 Mbps;

| Case        | Samples in the interval | What changes                                                              |
|-------------|-------------------------|---------------------------------------------------------------------------|
| Without SWO | 4399                    |                                                                           |
| With SWO    | 17594                   | `dma1_channel5_isr` appears at 4.72 %, and `trace_buf_drain` at 0.17 %    |

Note that the sample rate had to be increased in the second case for the effect to be seen at all. When it was taken
the target was sending nearly 18000 Program Counter samples a second, in TPIU frames.

<details>
<summary>Without SWO</summary>

     26.96%     1186 gdb_if_update_buf
     23.23%     1022 stm32f103_ep_read_packet
     21.82%      960 gdb_if_getchar_to
      6.66%      293 cdcacm_get_config
      6.54%      288 platform_timeout_is_expired
      5.61%      247 usbd_ep_read_packet
      4.86%      214 platform_time_ms
      3.90%      172 cdcacm_get_dtr
      0.13%        6 _gpio_clear
      0.06%        3 gpio_set_mode
      0.04%        2 swdptap_turnaround
      0.04%        2 swdptap_seq_out
      0.02%        1 swdptap_bit_in
      0.02%        1 swdptap_bit_in
      0.02%        1 swdptap_turnaround
      0.02%        1 platform_timeout_set
    -----------------
                4399 Samples

</details>

<details>
<summary>With SWO</summary>

     18.17%     3198 stm32f103_ep_read_packet
     17.35%     3054 gdb_if_getchar_to
     15.05%     2648 gdb_if_update_buf
     11.02%     1940 usbd_ep_read_packet
      9.24%     1627 platform_time_ms
      9.07%     1597 platform_timeout_is_expired
      7.93%     1396 cdcacm_get_dtr
      4.78%      842 cdcacm_get_config
      4.72%      831 dma1_channel5_isr
      1.52%      268 usb_copy_to_pm
      0.45%       80 stm32f103_poll
      0.17%       31 trace_buf_drain
      0.06%       12 usb_lp_can_rx0_isr
      0.05%        9 gpio_set_mode
      0.03%        7 swdptap_turnaround
      0.03%        7 swdptap_turnaround
      0.03%        7 _gpio_clear
      0.03%        7 usbd_poll
      0.03%        6 swdptap_seq_out_parity
      0.02%        5 swdptap_seq_out
      0.02%        4 swdptap_seq_in_parity
      0.01%        3 adiv5_swdp_low_access
      0.01%        2 swdptap_bit_in
      0.01%        2 swdptap_bit_out
      0.01%        2 _gpio_set
      (Anything < 0.01% removed)
    -----------------
               17594 Samples

</details>

# 8. Other sources of trace

As Karl Palsson pointed out in Issue #4, all that the tools need is a stream of 'clean' trace data. Normally that is
the network connection that `orbuculum` serves, but anything that provides such a stream on a TCP port will do. Point
`orbuculum` at it with `-s`, or a client with `-s` and `-p`.

A file that something else is writing can be turned into such a stream with netcat;

    > tail -f swo.dump.log | nc -v -v -l 9999 -k

## 8.1 OpenOCD

Taylorh140 made some good notes about getting OpenOCD working with the suite on an STM32F429 target. They are
repeated here.

OpenOCD has a directory of scripts that it uses for connecting, typically `..../share/scripts`. One line has to be
added to the script for the board or chip in use. Steps are;

1. Add the `tpiu config` line to the configuration file. This one opens a TCP server on port 3443 and says that the
   processor clock is 168 MHz;

   ```
   source [find interface/stlink.cfg]
   transport select hla_swd
   set WORKAREASIZE 0x20000
   source [find target/stm32f4x.cfg]
   reset_config srst_only

   tpiu config internal :3443 uart off 168000000
   ```

2. Start OpenOCD with `openocd -f <config_file>`. A line like `Info : DEPRECIATED 'tpiu config'` may be seen, and
   should be fine.

3. Connect a client directly to OpenOCD;

   ```
   > orbcat -s localhost:3443 -p ITM -c 0,"%c"
   ABCDEFGHIJKLMNOPQRSTUVWXYZ
   ABCDEFGHIJKLMNOPQRSTUVWXYZ
   ABCDEFGHIJKL...
   ```

If this does not work, the things to try are;

* Make sure that the device is connected.
* Make sure that it is powered on.
* Make sure that there are no typos in the `.cfg` file.
* Make sure that the application is running (`c` in gdb).
* Get help from the OpenOCD or Orbuculum Discord servers.

# 9. Reliability and speed

The short version is that if the probe _is_ reliable then Orbuculum is.

A whole chunk of work is constantly being done to make sure that the flow of data over both SWO and parallel trace is
reliable, but it depends heavily on the probe itself. There are factors outside our control (the USB bus that the
probe is connected to, for one) which could break it, and there is not much that can be done about those; the link
is one way, so there is no opportunity to send anything again, and there is no error detection or correction on the
link itself.

With that said, using ORBTrace we have sent gigabytes of data over SWO and parallel trace links with no errors, which
is pretty impressive given the speeds involved.

| Measurement                                            | Result                                                |
|--------------------------------------------------------|-------------------------------------------------------|
| ORBTrace, sustained transfer over a clean USB link     | 390 Mbits/sec                                         |
| 48 Mbps Manchester SWO, on the line                    | 5.4 MBytes/sec                                        |
| 48 Mbps Manchester SWO, user to user                   | 4.32 MBytes/sec                                       |
| 4 bit parallel trace on the same chip, user to user    | About 12.5 MBytes/sec. At this point the limit is how fast the processor can put data out, and not the capacity of the link |

> **Warning:** To reach these speeds there must be no hubs, and no devices contending for the bus, on the USB bus
> that the ORBTrace is attached to.

The SWO figures are from one test. An ORBTrace mini was set up with a target that sent repeated strings at maximum
speed over a 48 Mbps Manchester SWO link for an extended period. The strings were then collected and counted by
uniqueness;

```
$ time orbcat -c 0,"%c" | sort | uniq -c
      1 ABCDEFGHIJKLMNOPQRST
2385153869 ABCDEFGHIJKLMNOPQRSTUVWXYZ_*_abcdefghijklmnopqrstuvwxyz

real    490m37.616s
user    82m15.087s
sys    11m2.847s
```

That is 124.4 GBytes of user to user transfer, and 155.5 GBytes on the line, with no errors (assuming that my maths
is holding up). If the wiring is reliable, the link will be.

# 10. Testing

The tree has tests that are run with `meson test -C build`. Most of them are for [`orbmortem`](#63-orbmortem) and for
the ETMv3.5 and ETMv4 trace decoders that it sits on, and none of them need hardware. An ordinary build runs 42 tests
in a couple of minutes.

What each test checks, where the reference results come from and how new captures are made are all described in
[Tests/orbmortem/README.md](Tests/orbmortem/README.md).

## 10.1 What Continuous Integration runs

Continuous Integration runs `Tests/orbmortem/ci.sh` for every push and pull request
(`.github/workflows/test.yml`). The same script can be run by hand before a change is sent in;

```
$ Tests/orbmortem/ci.sh
```

```mermaid
flowchart TD
    S["Tests/orbmortem/ci.sh"] --> F["Build 'full'<br/>with the reference decoder"]
    S --> Z["Build 'sanitize'<br/>with the address and undefined<br/>behaviour sanitizers"]
    W[("OpenCSD, pinned in<br/>ci.sh")] -. "downloaded, checked against<br/>its hash and built" .-> F
    F --> FT["Every test, with all of the<br/>generated traces (about 175,000)"]
    H["Target and ORBTrace probe<br/>(only with --hardware)"] -.-> FT
    Z --> ZT["What a plain 'meson test' does"]
    FT --> R{"Did everything pass?"}
    ZT --> R
    R -- yes --> OK["Exit code 0"]
    R -- no --> BAD["Exit code not 0"]
```

| Build      | What is run                                                                                         |
|------------|-----------------------------------------------------------------------------------------------------|
| `full`     | Every test, with all of the generated traces (about 175,000), and the result checked against the Arm reference decoder |
| `sanitize` | What a plain `meson test` does, with the address and undefined behaviour sanitizers on                |

Both builds are made under `build-ci/`, and the logs are left in `build-ci/<build>/meson-logs`. All of it, from
nothing, takes under three minutes on a 32 processor machine.

| Option                | Meaning                                                                                    |
|-----------------------|--------------------------------------------------------------------------------------------|
| `--quick`             | Decode a few thousand generated traces and not all of them                                 |
| `--no-reference`      | Leave the reference decoder out. Nothing is then downloaded                                |
| `--no-sanitize`       | Leave the second build out                                                                 |
| `--keep`              | Use the builds that are already there, and do not start again                              |
| `--hardware=<target>` | Also run the tests that need a target (see [10.3](#103-tests-on-hardware))                 |

## 10.2 The reference decoder

The reference decoder is [OpenCSD](https://github.com/Linaro/OpenCSD). It is used by the tests as an independent check
and by nothing else, so it is not needed to build or to use the suite, and the build does not download it. `ci.sh` does; it
fetches the release that is pinned at the top of the script, checks it against the hash that is there, builds it and
leaves it in `build-ci/opencsd` for the next run. Set `OPENCSD_DIR` to use one that is already installed (1.9.0 or
later) in place of that.

## 10.3 Tests on hardware

The tests on hardware run the test program on a real target and check what `orbmortem` makes of the trace. They need
a target connected through an ORBTrace probe;

| `--hardware=` | Target     | Processor  | Trace protocol |
|---------------|------------|------------|----------------|
| `f730`        | STM32F730  | Cortex-M7  | ETMv4          |
| `f427`        | STM32F427  | Cortex-M4  | ETMv3.5        |

They are skipped, not failed, if there is no probe.

> **Warning:** The Continuous Integration service cannot run these. A change to the trace decoders or to `orbmortem`
> should have `Tests/orbmortem/ci.sh --hardware=<target>` run against it on a machine that has a target, for each of
> the two if possible.

## 10.4 The same from meson

The same things are available from meson directly, for a build that is already set up;

| Option                                         | Meaning                                                           |
|------------------------------------------------|-------------------------------------------------------------------|
| `-Dorbmortem_tests=quick\|full\|sample`        | How many generated traces are decoded (default `quick`)           |
| `-Dreference_decoder=auto\|enabled\|disabled`  | Whether the tests use the reference decoder (default `auto`, which is only if one is found). With `enabled` the configuration fails if there is not one |
| `-Dreference_decoder_dir=<directory>`          | Where OpenCSD is installed, if that is not where the compiler looks. `ci.sh` sets this |
| `-Dorbmortem_hardware=<target>,...`            | Targets that are connected, for which `meson test --suite hardware` then runs the tests on hardware |

# 11. Version and status

This is Orbuculum V2.3.0. Bugfixes for 2.3.x are done in this branch. Development is generally done in feature
branches and folded into main as those features mature.

Version 2.3.0 builds on 2.2.0. What it adds is;

* ETMv4 decode in `orbmortem`, including sources that speculate, and a reworked ETMv3.5 decode.
* A test suite for `orbmortem` and the trace decoders, which Continuous Integration runs (see
  [10. Testing](#10-testing)).
* A mode of `orbmortem` with no screen, which writes a report to a file (`-o`).
* Reading of the voltage and current of `vtref` and `vtpwr` by `orbtrace` (`-q`).
* Timestamps from the target to a resolution of a tenth of a microsecond.
* ITM rollover counters in `orbtop`, and pacing when it reads directly from a file.
* STM32 Cortex-M33 support (tested on an STM32U5A5).
* Better mapping of 8 bit colour to 24 bit in `orblcd`, and messages shorter than a word.
* Better demangling of C++ names.

> **Warning:** Every client now stops with an error if `-s` is given without `-p`. Before this version all but
> `orbtop` assumed the legacy protocol in that case. A script that uses `-s` has to have `-p ITM` (or `-p ETM` for
> `orbmortem` and `orbprofile`) added to it.

Version 2.2.0 moved the suite from the legacy protocol to orbflow (see
[2.4](#24-orbflow-and-the-legacy-protocol)). For the full benefit of that, use ORBTrace mini version 1.4.0 or higher.
The suite works with earlier versions, but without TPIU removal in the probe and without the improved protocol from
the probe to the host.

The code is in daily use, and small issues are patched as they are found. Any bug in a release version is treated as
a high priority issue. Functional enhancements are folded in as time permits. Progress is currently reasonably rapid,
and patches are always welcome. The full list of changes is in [CHANGES.md](CHANGES.md).

# 12. Abbreviations

| Abbreviation | Meaning                                                                                        |
|--------------|------------------------------------------------------------------------------------------------|
| BMP          | Black Magic Probe, a debug probe                                                               |
| CMSIS        | Common Microcontroller Software Interface Standard, the Arm header files for Cortex-M          |
| CMSIS-DAP    | The Arm debug probe protocol, carried over USB                                                 |
| COBS         | Consistent Overhead Byte Stuffing, the framing that orbflow uses                               |
| DWT          | Data Watchpoint and Trace unit. The source of Program Counter samples and exception trace      |
| ELF          | Executable and Linkable Format, the file that holds the program and its symbols                |
| ETM          | Embedded Trace Macrocell. The source of instruction trace. ETMv3.5 and ETMv4 are versions of its protocol |
| ITM          | Instrumentation Trace Macrocell. The source of the software channels                           |
| MTB          | Micro Trace Buffer                                                                             |
| NRZ          | Non Return to Zero; UART encoding                                                              |
| OFLOW        | Orbflow, as it is named in options                                                             |
| PC           | Program Counter                                                                                |
| RZ           | Return to Zero; Manchester encoding                                                            |
| SWO          | Serial Wire Output, the single pin trace output                                                |
| TPIU         | Trace Port Interface Unit, which frames trace so that several streams can share the pins       |
