# orbmortem tests

Abbreviations used here are;

| Abbreviation | Meaning |
|--------------|---------|
| CI           | Continuous Integration |
| ETM          | Embedded Trace Macrocell, the trace source in a Cortex-M core. ETMv3 (of which ETMv3.5 is the last version) and ETMv4 are its two trace protocols |
| MTB          | Micro Trace Buffer |
| ELF          | Executable and Linkable Format, the image that is traced |
| IT block     | The instructions made conditional by a Thumb If-Then instruction |
| A-sync, I-sync | Alignment and instruction synchronisation packets of ETMv3 |
| P-header     | The ETMv3 packet that says which instructions were executed |
| LSiP         | Load/Store in Progress, a form of I-sync |
| P0 element   | An ETMv4 trace element that can be committed or cancelled |
| OpenCSD      | The Arm reference trace decoder |
| ORBFLOW      | The framed stream that orbuculum serves |
| DWARF        | The debug information format that an ELF carries; where functions and source lines are described |

These check that orbmortem turns a trace back into the program flow that actually happened; the
decoding of the trace, the reading of the image (functions, source lines, instructions), the
reconstruction of the flow, and the front end.

Everything here but one runs as part of `meson test`, with no hardware and nothing but `python3` needed. The
one is `hwtest.sh`, which runs the same checks on a target that is connected, and makes new captures.

| Test (`meson test` name)             | Script           | What it covers                                                       |
|--------------------------------------|------------------|----------------------------------------------------------------------|
| `orbmortem-etm4-flow*`               | `run_test.py`    | Traces captured from real hardware, in four ETM configurations       |
| `orbmortem-etm35-flow*`              | `run_test.py`    | The same from an ETMv3.5 trace source, in two configurations         |
| `orbmortem-instruction-classifier`   | `test_disasm.py` | Every Thumb instruction encoding; size, is it a branch, where to     |
| `orbmortem-symbols`                  | `test_symbols.py`| Function and source line tables, against the toolchain's view        |
| `orbmortem-loader`                   | `test_loader.py` | The same for awkward images; no debug information, C++, split functions, code at zero, an image that changes |
| `orbmortem-synthetic-traces*`        | `test_synth.py`  | Thousands of generated traces; every packet form, every circumstance |
| `orbmortem-synthetic-traces-etm35`   | `test_synth3.py` | The same for ETMv3                                                   |
| `orbmortem-interactive`              | `test_ui.py`     | The interactive front end, driven through a pseudo terminal          |
| `orbmortem-report-checker`           | `test_checker.py`| Self test of `check_report.py`                                       |
| `orbmortem-hardware-<target>`        | `hwtest.sh`      | All of the first row done afresh on a connected target, plus a live feed. Only with `-Dorbmortem_hardware=<target>` |
| `orbmortem-reference-*`              | `test_reference.py`, `test_synth.py --reference`, `test_synth3.py --reference` | The same traces through the Arm reference decoder. Only if OpenCSD 1.9.0 or later is found |

## Running all of it

`meson test` on an ordinary build takes a couple of minutes and runs a sample of the generated traces. For
everything that can be done without hardware, which is what CI runs (`.github/workflows/test.yml`);

    Tests/orbmortem/ci.sh

That makes two builds under `build-ci/` and runs the tests on each;

| Build      | Configured with                                                    | What is run                                    |
|------------|--------------------------------------------------------------------|------------------------------------------------|
| `full`     | `-Dreference_decoder=enabled -Dreference_decoder_dir=... -Dorbmortem_tests=full` | Every generated trace, about 175,000, and the reference decoder on all of the captures, all of the speculative ETMv4 traces and all of the ETMv3 ones |
| `sanitize` | `-Db_sanitize=address,undefined`                                   | What a plain `meson test` does, stopping at the first sanitizer report |

`--quick`, `--no-reference` (nothing is downloaded), `--no-sanitize` and `--sanitize-only` cut it down; `--keep` reuses the builds.
`--hardware=f730` (or `f427`) adds the tests on hardware (below) to the first build, for a machine that has the target
connected. The exit code is zero only if everything passed. All of it, from nothing and including the two builds and
the tests on hardware, is under three minutes on a 32 processor machine.

## Where the truth comes from

A test is only as good as what it compares against. Three independent sources are used, none of which
is orbmortem or shares code with it;

1. **The target itself.** The flow test image is built with `-finstrument-functions`; its entry hook
   writes the address of every function entered into a log in target RAM, which is read back after the
   run. This knows nothing about trace. It covers the whole run, including the parts where interrupts
   arrive at arbitrary times.
2. **A reference execution** (`sim/armsim.py`). The image is run in an instruction set emulator
   (Unicorn), with the ARMv7-M exception model (priorities, masking, preemption, tail-chaining, fault
   escalation, both stacks) on top. This gives every instruction executed, the outcome of every branch,
   and every exception entry and return, in order; `data/flowtest.truth.gz`. Where the image's behaviour
   does not depend on interrupt timing, the trace from real hardware must decode to exactly this.
3. **An independent reading of the instruction set** (`thumb_ref.py`), written from the Arm ARM and the
   ETMv4 specification's list of what counts as a branch (Appendix F), and the toolchain's own tools
   (`nm`, `addr2line`) for functions and lines.

The emulator and the hardware check each other; the trace from the F730 and the emulated execution agree
instruction for instruction over the deterministic parts of the run, in every configuration, and so do the trace
from the F427 and the emulated execution of the image built for that.

How soon a core acts on an exception that the program has just pended, or unmasked, is a property of the core and
not of the architecture, and the image does both. The emulator is told (`--pend-latency`, `--pend-latency-narrow`,
`--unmask-latency`; `SIM_ARGS` in the target's profile). A Cortex-M7 executes one more instruction after one that
pends an exception and none after one that unmasks one. A Cortex-M4 is seen to execute one more after either, and
two after a 16 bit instruction that pends one.

## The flow test image

`target/` is a small bare metal image for ARMv7-M. It has no vendor dependencies and runs from RAM, so
target flash is not touched. It contains;

* loops, if/else chains, a dense `switch`, calls through function pointers, recursion deeper than both
  the ETM return stack and orbmortem's own, mutual recursion
* every T32 instruction that an ETM treats as a branch; `b`, `b<cond>` (all fourteen conditions, both
  widths, taken and not), `bl` (near and far), `cbz`/`cbnz`, `bx`, `blx`, `mov pc`, `add pc`, `pop`
  and `ldm`/`ldmdb` with `pc` (narrow and wide, any base register), `ldr pc` in every addressing mode,
  `tbb`/`tbh` (table at `pc` and elsewhere), `isb`
* each of those that can be, as the conditional last instruction of an IT block, executed and not
* things that are not branches but could be mistaken for them; `wfi`/`wfe` (both widths), `sev`, `yield`,
  `dsb`, `dmb`, `clrex`, `mov rX, pc`, IT blocks with no branch in them
* calls and returns that do not pair up; tail calls, returns through more than one level (as `longjmp`),
  calls made without `bl`, `bl` used to get the program counter
* a long run with no branches that ends in a branch, and one that ends in an exception
* code a long way away from the rest, code with no symbol or debug information, and code that is not
  in the image at all (copied to RAM and run from there)
* exceptions; SVC, PendSV, SysTick, NMI and four external interrupts, arranged to preempt, nest three
  deep and tail-chain; held off by PRIMASK, BASEPRI and FAULTMASK in turn and taken when released
* faults; undefined instruction, divide by zero, bus fault on data and on instruction fetch (a call to
  an address with nothing at it), each with its own handler and escalated to HardFault, in thread mode,
  in a handler, and on the process stack. The handlers change where they return to.
* two threads on the process stack with a context switch between them, so that exceptions return to
  somewhere other than where they came from
* all of the above again with SysTick arriving at arbitrary points

Build it with `make -C target` (needs `arm-none-eabi-gcc`). `RAM_ORIGIN`, `RAM_LENGTH`, `FAR_ORIGIN` and
`CPU` can be set on the make command line for targets where the defaults (STM32F7, Cortex-M7) do not suit,
and `-DBAD_ADDRESS=` if `0x30000000` is not somewhere that faults.

## Captures from hardware (`run_test.py`)

| Files in `data/`            | What                                                                      |
|-----------------------------|---------------------------------------------------------------------------|
| `flowtest.elf`, `.sym`      | The image the captures were made with, and its `nm -n -S` output          |
| `flowtest.truth.gz`         | Reference execution of that image                                         |
| `flowtest.lines.gz`         | Its functions, and the source line of every instruction (from `addr2line`) |
| `flowtest_bb0.*`            | Capture, branch broadcast off; `.oflow` trace, `.calls` the target's log  |
| `flowtest_bb1.*`            | Branch broadcast on (destination of every taken branch traced)            |
| `flowtest_rs0.*`            | Return stack off                                                          |
| `flowtest_cc.*`             | Cycle counting on                                                         |
| `flowtest_f427.elf`, `.sym`, `.truth.gz`, `.lines.gz` | The same program built for the ETMv3.5 target, and the same things for it |
| `flowtest_f427_bb0.*`       | Capture from it, with only the destinations of indirect branches traced   |
| `flowtest_f427_bb1.*`       | ...and with the destination of every branch traced (`ETMCR` bit 8)        |

The first set were captured from an STM32F730 (Cortex-M7, ETMv4) and the second from an STM32F427 (Cortex-M4,
ETMv3.5), both through an ORBTrace mini. For each;

* `check_report.py` checks the report against the target's log of function entries, that the flow is
  self consistent (each instruction reachable from the one before, returns going back to where a shadow
  call stack says, with allowance for the deliberate exceptions to that above), and that everything the
  image is supposed to exercise turned up.
* `check_exact.py` compares the report with the reference execution, element by element, over the two
  parts of the run that do not depend on when SysTick arrives (about 35,000 instructions, branch
  outcomes and exceptions), and over the run of code that is not in the image.

Trace overflows are part of this. With branch broadcast on, a tight loop on a Cortex-M7 makes trace
faster than a four bit port can carry it (the port moves half a byte per core clock; a taken branch
every two or three cycles needs three bytes), this ETM cannot stall the core, and so its FIFO overflows.
That is the target losing trace, not anything downstream. orbmortem has to say so and resume correctly
afterwards; every unbroken run in the report must still match the reference exactly, and a minimum
fraction of the reference must be accounted for.

Code that is not in the image cannot be followed, and orbmortem must not pretend otherwise; it has to
say that flow is not known, and resume when the trace next gives an address it has code for.

To check a capture by hand, or to look at the report;

    ./run_test.py --orbmortem ../../build/orbmortem --elf data/flowtest.elf --sym data/flowtest.sym \
                  --truth data/flowtest.truth.gz --trace data/flowtest_bb0.oflow \
                  --calls data/flowtest_bb0.calls --report /tmp/bb0.report

This uses orbmortem's non-interactive mode, which is useful in its own right;

    orbmortem -P ETM4 -e image.elf -f capture.oflow -o report.txt

`-f` takes what `orbuculum -o` (or `oflow_capture.py`) writes. Add `-p ETM` if the file is a raw trace
stream rather than ORBFLOW.

## Instruction classification (`test_disasm.py`)

orbmortem can only follow atoms if it agrees with the ETM, for every instruction, about how long it is,
whether it is a branch, and where a direct branch goes. `tools/disclass.c` exposes what orbmortem's
loader makes of an instruction; this test feeds it every 16 bit encoding, every form of every 32 bit
branch, and a large random sample of everything else (about 400,000 encodings) and compares with
`thumb_ref.py`.

The loader also says which of the indirect branches are returns from a subroutine (the PC loaded from LR or
from the stack). orbmortem makes no use of that, but anything that keeps track of calls needs it, so it is
checked here in the same way.

## Functions and lines (`test_symbols.py`)

Every function the toolchain knows about must be found, with the same extent, and every instruction
address must be attributed to the same source file and line as `addr2line` gives it.

## Awkward images (`test_loader.py`)

The flow test image is well behaved; it is C, all of it has debug information, and every function is in one
place. `target/loader/` builds five small images that are not, and `data/loader/` holds them along with what the
toolchain says is in each (`.ref`; function symbols from `readelf`, demangled names from `c++filt`, lines
from `addr2line`). As everywhere else, the toolchain is only needed to make those and not to run the test.

| Image         | What is awkward about it                                         | What must be so                                      |
|---------------|------------------------------------------------------------------|------------------------------------------------------|
| `mixed.elf`   | C++ with debug information, linked with C and assembly that have none | Functions with no debug information are found from the ELF symbol table. Names demangle to what `c++filt` gives, including for functions that only one file can see. Two functions of the same name in two files stay two functions. A function written in a header belongs to the header. A function symbol with no size runs up to the next one, and a label is not a function |
| `nodebug.elf` | The same with the debug information stripped                     | Every function is still found, and no lines are      |
| `zero.elf`    | Code from address zero up, and a function the linker threw away  | The function at zero is found with its own lines; the one thrown away is not, although what is left of its debug information says that it is at zero too |
| `split4.elf`  | A function in two places (`.debug_ranges`, DWARF4)               | Both parts are found, as the one function            |
| `split5.elf`  | The same (`.debug_rnglists`, DWARF5)                             | Both parts are found, as the one function            |

All of them get the checks that `test_symbols.py` makes too, once with names as the debug information has them
and once demangled. Demangling is done by the C++ runtime (`__cxa_demangle`); a build that has none says so, and
the demangled half is left out.

The last two images are x86-64, because gcc will not split a function for Arm. Nothing here is run, and the
reading of functions and lines does not care what the instructions are.

`addr2line` is not believed for the function at zero in `zero.elf`. It reports the lines of the function that was
thrown away, which is exactly the mistake that the loader is being checked for.

Finally, the loader has to notice when the image it read is no longer the one on disk, because a rebuild in the
middle of a session is ordinary. An image is loaded and then left alone, written to, made longer, replaced by
another file with the same size and times (which is what a linker does), and deleted. Only the first of those
may still be reported as valid.

To make the images and references again (needs `arm-none-eabi-gcc`, `arm-none-eabi-g++` and a host `g++`);

    make -C target/loader

## Synthesised traces (`test_synth.py`)

Hardware produces the packets it chooses to, and exceptions land where they land. `sim/etm4enc.py` turns
the reference execution into ETMv4 trace, following the specification's rules for what is generated when
(return stack, branch broadcast, address compression, exception forms), under control of the test. The
suites are;

| Suite        | What is varied                                                                                |
|--------------|-----------------------------------------------------------------------------------------------|
| `configs`    | Return stack, branch broadcast, every atom format, address forms, sync interval, timestamps, context packets, the whole run each time |
| `starts`     | Trace turned on at every kind of place                                                        |
| `exceptions` | An exception taken at every kind of place, in each packet form                                |
| `wraps`      | A buffer that starts at an arbitrary byte, as a wrapped post-mortem buffer does               |
| `holes`      | Overflows and trace off/on gaps at every kind of place                                        |
| `fuzz`       | Damaged, truncated and random data. Nothing is expected of the report; it must not crash or hang |
| `spec`       | A trace unit that speculates (see below), at depths from 1 to 200, with all of the above      |

The report for each must match what was encoded, exactly. `meson test` runs a sample of each (`--quick`,
about 4,300 traces); leave `--quick` off for the full sweep (a few minutes);

    ./test_synth.py --orbmortem ../../build/orbmortem --elf data/flowtest.elf --truth data/flowtest.truth.gz

`--wfx-branch` generates trace for an ETM that reports WFI and WFE as branches (`TRCIDR2.WFXMODE`), and
runs orbmortem with `-W` to match. The F730 is not one of these.

All of these can be pointed at a build with the address and undefined behaviour sanitizers on
(`meson setup -Db_sanitize=address,undefined -Db_lundef=false`), which is how out of bounds accesses that happen not
to crash get found. Run it with `ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 meson
test -t 10`, as `ci.sh` does. If something makes that build too slow to be borne, `-Dorbmortem_tests=sample` has
`test_synth.py` decode one trace in 25 (`--every 25`).

Making the traces is most of the work, so `test_synth.py` shares it out between as many copies of itself as there
are processors (`--jobs`). The complete sweep is about half a minute on 32 of them, and a couple of minutes on 4.

### Speculation

An ETMv4 trace unit with a maximum speculation depth that is not zero (`TRCIDR8.MAXSPEC`) reports what the PE does
before it is certain that it will stand. It then commits it, cancels it, or says that a branch went the other way
(IHI0064H.a 2.6.1, 5.2.18 to 5.2.20). orbmortem is told the depth with `-S`, and then only reports what was
committed. Anything still unresolved when the trace runs out, or is lost, is reported after a line saying that it is
speculative. Without `-S` everything is reported as it arrives, as before, and a cancel or a correction gets a line
saying that what is above it is wrong.

The F730 has a depth of 1 and never cancels anything, so the captures only exercise commits. The rest is generated;
`sim/etm4enc.py` models a trace unit that

* traces a conditional branch the wrong way and then corrects it (`flip`), possibly after it has committed it (`late`)
* carries on down the wrong path from such a branch, for as far as the depth allows, and then cancels that (`wrong`)
* runs on past the point that an exception is taken from, and cancels that (`exc_cancel`)
* gives the wrong destination for an indirect branch, followed by the right one (`wrong_addr`)
* commits when it has to, as soon as it can, or at random (`commit`), and may leave things uncommitted at the end (`final`)

using every form of the Commit, Cancel (formats 1 to 3) and Mispredict packets, with real and cancelled atoms
sharing packets. What was really executed is still exactly what has to come out. The suite also has buffers that
start and stop at every byte, a source that speculates when orbmortem was not told so (or was told too small a
depth), a cancel that reaches back to before the trace began, and damaged trace.

### The reference decoder

`tools/ocsdflow.c` is a wrapper around OpenCSD, the Arm reference decoder, that takes the arguments orbmortem does
and writes a report in the same form. It is not part of orbmortem, and nothing but these tests uses it. It is built,
and the `orbmortem-reference-*` tests registered, if `meson setup` finds OpenCSD 1.9.0 or later (earlier ones get M
profile exception returns wrong). The build does not download it. `ci.sh` does; it fetches the release pinned at the
top of the script, checks it against the hash there, builds it with its own makefile and leaves it in
`build-ci/opencsd`. To use that one, or any other that is not where the compiler looks, from a build of your own;

    meson setup build-ref -Dreference_decoder=enabled -Dreference_decoder_dir=$PWD/build-ci/opencsd/1.9.0

`-Dreference_decoder=disabled` leaves it out even if it is installed. To change the release, change the version and
the hash in `ci.sh`, and the version that `meson.build` and `tools/ocsdflow.c` ask for.

`test_reference.py` decodes a capture with both and compares the two reports. `test_synth.py --reference` runs the
generated traces through it in place of orbmortem, which checks the generator rather than orbmortem; a trace that
both decoders and the generator agree on is unlikely to be wrong. Things it is known to do differently are left out
when it is the one being run;

* A branch that is corrected after it has been committed stays as it was. (5.2.18; "A P0 element for a branch
  instruction might be mispredicted after it has been committed".)
* The Ignore packet is rejected unless the source says that it is ETMv4.3 or later.
* Nothing that was not committed by the end of the trace is reported at all.
* Having reached code that is not in the image it will carry on from a return address that it had from earlier,
  without saying that there is a gap.

With ETMv3 traces (`test_reference.py --protocol ETM3.5`, `test_synth3.py --reference`) there are these as well;

* An exception has no return address, as there is none in the protocol; orbmortem works it out, and only which
  exception it was is compared. The number is given as it is in the packet, and `tools/ocsdflow.c` converts it.
* An instruction that an exception cancels (IHI0014Q 7.5.2) is reported all the same, unless it happens to be the
  only thing that the decoder has not yet passed on. It means to hold the last instruction of each P-header back
  in case, but `OcsdGenElemList::pendLastNElem()` only does so if asked to hold back at least as many elements as
  there are. `test_reference.py` leaves such an instruction out of what the reference decoder said, where it is at
  the address that orbmortem says the exception returns to, and says how many times it did so. The generator
  is not asked for any when the reference decoder is being run. The same goes for a cancelled exception return.
* A fetch that faults is traced as an instruction and then cancelled. It reports that there is no code there and
  then the exception; `tools/ocsdflow.c` leaves the first out if the second follows.
* An A-sync of more than five zeros anywhere but at the start of the trace is rejected, although any number from
  five up is allowed (7.10.4).
* The instruction that a Load/Store in Progress I-sync says was executed is left out (its source marks that as still to be done).
* A buffer that ends part of the way through an I-sync gets an instruction reported where nothing was executed.

## Synthesised ETMv3 traces (`test_synth3.py`)

`sim/etm3enc.py` does for ETMv3 what `sim/etm4enc.py` does for ETMv4, as a model of the macrocell side of IHI0014Q
chapter 7 for an ARMv7-M processor; one atom for every instruction, P-headers in both formats, branch packets of
every length in both the original and the alternative encoding, the destination of every branch or only of the
indirect ones, exceptions with one and two information bytes, exceptions that cancel the instruction that they
are taken at, exceptions that cancel the exception return before them, the return from exception packet, I-sync
for each reason and in Load/Store in Progress form, A-sync of every permitted length, timestamps, trigger and
ignore packets. The suites are those of `test_synth.py`, less `spec`; there is no speculation in ETMv3. Every form
that the generator can make has to have been made by the time that `configs` is done, or that is a failure.

Where an exception will return to has to be reported when it can be known and reported as not known when it cannot;
after an indirect branch whose destination the macrocell did not get as far as tracing. An exception that follows
straight on from the return from another is reported as tail chained, which is all that the trace can say of it.

What the decoder does with each packet on its own (including the things that orbmortem makes no use of; cycle
accurate P-headers, cycle counts, context ID, VMID, Gray coded and 64 bit timestamps, data trace packets being
stepped over, ARM and Jazelle state, the deprecated ARM exception form, non-M exception numbers, reserved headers)
is checked by `Tests/test_etm35.c`, every case in which is taken from a figure, table or example in the specification.

## Interactive front end (`test_ui.py`)

Runs orbmortem on a pseudo terminal; from a file, with nothing to connect to, and from a live feed (the
test plays orbuculum's part). Every key it responds to is pressed, the terminal is resized, and the
report it saves must be byte for byte what the non-interactive mode writes for the same data.

## Running on hardware (`hwtest.sh`)

The following are needed before it is run;

* An ORBTrace probe connected to the target for debug and for parallel trace.
* `arm-none-eabi-gcc` and `arm-none-eabi-gdb`.
* `blackmagic` (the Black Magic Debug App, used as the gdb server through the probe).
* A built orbuculum tree.
* No orbuculum already running.

Note that the target is reset at the end, so it goes back to running whatever is in its flash. The image runs
from RAM and the flash is not written.

    ./hwtest.sh                   # everything, on the target that is connected (an F730 unless -t says otherwise)
    ./hwtest.sh -v "bb0 live"     # only some of it
    ./hwtest.sh -n 10             # all of it, ten times over
    ./hwtest.sh -u                # ...and replace the reference files in data/ with the ones that pass

or, as part of the test suite, which is how to have it run with everything else;

    meson setup build -Dorbmortem_hardware=f730 -Dreference_decoder=enabled -Dreference_decoder_dir=$PWD/build-ci/opencsd/1.9.0
    meson test -C build --suite hardware

With no probe connected that test is skipped, not failed, so the option can be left set. Results are left in
`<build>/hwtest-<target>`. All of it takes about a minute.

What is done, in order;

| Step                 | What it is                                                                                     |
|----------------------|------------------------------------------------------------------------------------------------|
| Identification       | The core and trace source ID registers are read and must be what the target profile says. This is what catches the wrong `-t`. The speculation depth for `-S` is taken from what the target says (`TRCIDR8`) |
| `bb0` `bb1` `rs0` `cc` | The image is run with the trace source in each configuration (see `data/` above) and the trace recorded |
| `w2` `w1`            | The first configuration again over a two bit and a one bit trace port                          |
| `live`               | The first configuration again with the interactive orbmortem connected to orbuculum throughout, taking the trace as it arrives. What it saves must be byte for byte what is made of the recording of the same run |

and every one of those runs is checked;

| Check (name in the summary) | Against                                                                                   |
|-----------------------------|-------------------------------------------------------------------------------------------|
| `flow`                      | The target's own log and the reference execution, exactly as for the stored captures      |
| `flow, no -S`               | The same, with orbmortem not told the speculation depth                                   |
| `reference decoder`         | OpenCSD, if the build has it (`-Dreference_decoder=enabled`)                              |
| `interactive`               | (`live` only) the report saved from the screen against the one from the recording         |

The reference execution is remade for the image as built, which needs the `unicorn` python package;
`SIM_PYTHON` names a python that has it (a virtual environment will do). Without it the stored reference
is used, if the image is identical to the stored one.

### Targets

What is specific to a target is in `targets/<target>.sh`, and what is specific to a trace protocol in a file
that it reads in (`targets/etm4.sh`). Both say at the top what they have to provide. `hwtest.sh` and the checkers
know nothing about either.

| File              | Says                                                                                           |
|-------------------|------------------------------------------------------------------------------------------------|
| `targets/f730.sh` | What the target must identify as, how its trace port is enabled for a given width, how the probe is set up, where the image's RAM is, what to run by default |
| `targets/etm4.sh` | Which configurations the trace source has and what each means in register terms, which ID registers to read, what orbmortem is to be told (`-P`, `-S`), whether the reference decoder can be used |
| `targets/f427.sh` | The same as `f730.sh` for an STM32F427 (Cortex-M4). Also where to go for a bus fault on this part, what has to be set for the debugger to survive the core sleeping, and how the emulator is to time exceptions (`SIM_ARGS`) |
| `targets/etm35.sh` | The same as `etm4.sh` for ETMv3.5 |

For another target, copy the one with the same trace protocol and change what differs. The image, the target's log,
the reference execution and all of the checks are the same whatever the trace protocol. The stored captures of
another target need their own `DATA_PREFIX`, and their own rows in `meson.build`.

The recording is started before the trace source is enabled, not just before the core is set running. An ETMv3
sends its alignment synchronisation when it is enabled, and a recording that misses it has nothing that can be
decoded until the next one is sent, a thousand bytes later.

Anything a profile sets can be overridden from the environment for one run (see the top of `hwtest.sh` for the full list);

| Variable        | Purpose                                                 | Default                |
|-----------------|---------------------------------------------------------|------------------------|
| `TRACE_SETUP`   | Command from `Support/gdbtrace.init` to enable the port | from the profile       |
| `ORBTRACE_ARGS` | Probe configuration                                     | from the profile       |
| `MAKE_ARGS`     | Passed to the image build                               | from the profile       |
| `TRACE_PROTO`   | Trace protocol for orbmortem                            | from the profile       |
| `SPEC_DEPTH`    | Speculation depth of the source, for `-S`               | read from the target   |
| `GDBSERVER`     | Use this gdb server instead of starting blackmagic      |                        |
| `SIM_PYTHON`    | python with `unicorn`, for the reference execution      | `python3`              |
| `MAX_OVERFLOWS` | Overflows tolerated where they are expected             | `30`                   |

Things worth knowing;

* The image is run once, unrecorded, before the recorded run. The probe can mangle the first few
  hundred bytes after the trace port is first enabled.
* The image takes faults on purpose, so the script turns the debugger's vector catch off.
* The emulator has one number in it that comes from the hardware; an exception pended by a write to the
  NVIC or ICSR is taken one instruction later than the write (`--pend-latency`). That is what a
  Cortex-M7 does. If the exact comparison fails on another core at the first software pended interrupt,
  this is where to look.

## Adding cases

Add the code to `target/flowtest.c` (C, automatically logged) or `target/asmflow.S`/`asmforms.S`
(assembly; call one of the `m0`..`m7` markers to leave evidence of the path taken) and call it from
`t_forms()` or `main()`. Anything whose course depends on interrupt timing belongs between the first
`t_systick()` and the last `t_asm()` in `main()`; everything outside that is compared exactly. Then
`./hwtest.sh -u` on hardware and commit the new `data/` files along with the source. If the new case
uses an instruction or exception that must be seen, add it to the lists at the top of `run_test.py`.

## What is not covered

* MTB goes through the same flow reconstruction, but there are no captures or generators for it here.
* ETMv3 cycle accurate tracing, context ID and data tracing in orbmortem itself. The decoder handles them
  (`Tests/test_etm35.c`), but it has to be told that the source is set up for them (`TRACEDecoderSetETM35Capabilities`)
  and orbmortem has no option to do so. Without that a trace with any of them in it will not decode.
* ETMv3 sources that are not ARMv7-M. The decoder handles ARM and Jazelle state and the other exception numbering;
  orbmortem assumes Thumb and ARMv7-M, as it does for ETMv4.
* A32 code. Everything here is T32, as it is on any M profile core.
* Conditional instruction trace (C and R elements) and data trace. The packets are decoded, and unit tested by
  `Tests/test_etm4.c`, but orbmortem only reports that they were there. No M profile ETM generates them.
* Cancel and Mispredict from real hardware. No hardware that we have produces them; see Speculation above.
* What a cancel does to timestamps and cycle counts that arrived in the part that is cancelled. They are kept, as the
  specification says, but nothing checks it.
* A function in more than one place as an Arm toolchain would describe it. No Arm gcc that we have will make one, so
  the images for that are x86-64. The debug information is in the same form whatever the processor.
* Noticing a changed image on Windows. The test runs anywhere, but a replacement with the same size and times is only
  told apart by being a different file, and Windows does not say.
* Lazy floating point stacking. It changes what is on the stack, not what is in the trace.
