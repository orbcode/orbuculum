# orbtop tests

`orbtop` turns a stream of Program Counter (PC) samples into a table of where the time went. These tests feed it
streams that were made for the purpose and check everything that it writes; the table on the console, the JSON, the
'current' file and the history file.

They exist because of one change in particular. `orbtop` used to get its symbols by running objdump and reading the
listing. It now reads the Executable and Linkable Format (ELF) file directly, with the same loader that `orbmortem`
uses, and what it reports was not supposed to change as a result. Where it did change, the tests are how that is known.

## Running them

```
$ meson test -C build orbtop-output
```

or, by hand;

```
$ python3 Tests/orbtop/test_orbtop.py --orbtop build/orbtop --images Tests/orbmortem/data --data Tests/orbtop/data
```

Nothing but Python and the `orbtop` that was built is needed. The toolchain is only needed to make the test data again.

## What is in a run

There are five images, which are the ones that the `orbmortem` tests use (`Tests/orbmortem/data`);

| Image           | What it is there for                                                              |
|-----------------|-----------------------------------------------------------------------------------|
| `flowtest`      | C and assembler, with labels in the middle of routines and tables in the code     |
| `flowtest_f427` | The same thing built for another target                                           |
| `mixed`         | C++, with templates, namespaces and two file-local functions of the same name     |
| `nodebug`       | The same code with no debug information at all                                    |
| `zero`          | Code at address zero, next to code that the linker threw away                     |

For each image `itmgen.py` makes these streams from the list of its instructions (`data/<image>.addr`);

| Stream       | What is in it                                                                              |
|--------------|--------------------------------------------------------------------------------------------|
| `every`      | Every instruction of the image once, with sleeps, interrupts and addresses outside the image |
| `weighted`   | Every instruction between one and seven times, shuffled, so that many rows have the same count |
| `hot`        | Most of the samples in a few places, as a real program has them                            |
| `between`    | Addresses in the code that are not the start of an instruction (vector tables, literals)   |
| `empty`      | No samples                                                                                 |
| `strangers`  | Only samples that are not in the image                                                     |
| `exceptions` | Samples with exception entry, exit and resume, timestamps, event counters and an overflow  |
| `framed`     | `weighted`, in Orbuculum flow protocol (OFLOW) frames                                      |
| `othertag`   | Two streams in OFLOW frames with different tags, of which only one is wanted               |

The first three go through seventeen sets of options (`-l`, `-R`, `-r`, `-c`, `-D`, `-d`, `-E` and combinations of
them) and the rest through the few that matter to them, which makes 64 cases for each image. One more test replaces the
ELF file underneath a running `orbtop` and checks that samples are then attributed to the new one.

## What is checked

There are three checks, and they do not lean on each other.

1. **Against expected output.** Everything that was written is compared, byte for byte, with `data/<image>.expected.gz`.
   Only the time of day and the measured interval are taken out first.
2. **Against the binutils.** For every case that reports lines, the table is worked out again from what objdump and
   addr2line said about each instruction when the test data was made (that is in `data/<image>.addr` too), and it has
   to come to the same counts. This is what says that the answers are right, and not merely the same as last week.
3. **Against another build.** With `--reference` every case is run through two builds of `orbtop` and one is compared
   with the other. Each sample that is reported differently has to be accounted for by a reason that the test knows
   about, or it is an error.

## How the new symbol reading compares with the old

The third check was run with the last build that used objdump as the reference. It has to be run from where the
sources of the images are, because that build loses most of its line numbers if objdump cannot find them;

```
$ python3 Tests/orbtop/test_orbtop.py --orbtop build/orbtop --images Tests/orbmortem/data --data Tests/orbtop/data \
      --reference <old orbtop> --sources Tests/orbmortem/target -v
```

Of the 320 cases 167 were the same to the byte. No sample moved from one function to another in any of them. In the
other 153 these are the only things that happened, and all of them are the old build being wrong;

| What the old build did                                                    | Where it shows                    |
|---------------------------------------------------------------------------|-----------------------------------|
| Reported line 0 for code that has a line. It could not read a line from objdump that ended in `(discriminator n)`, and it forgot the line whenever a label was not followed by a new one | With `-l` |
| Reported `No Source` as the file of a label that had no line of its own straight after it | The filename, so with `-R` and in the JSON |
| Reported `Unknown` for an address that was not the first byte of a line of the listing | Never for a real sample, which is always the address of an instruction. Vector tables and literals only |
| Reported the lines of a function that the linker had thrown away for the function at address zero. That one is objdump itself, and addr2line does the same | `zero` only |

For the two `flowtest` images, which are the ones that look like real firmware, that comes to about 110 of 1960
instructions with a line number where there was a 0, and about 10 with a filename where there was `No Source`. Without
`-l` the `mixed`, `nodebug` and `zero` images give the same output from both builds in every case but `between`, which
is made of addresses that a real sample cannot have.

Two things were done so that the rest would stay the same, and both are worth knowing about;

- A function is what the listing would call one (the symbol module, `Src/symbols.c`, asks the loader for this). Everything from one label in the code to the next goes by the name
  of that label, whether or not it is a function, and where several labels are at one address the choice between them
  is made the way objdump makes it. The loader does this when it is asked for `labels`, and `orbmortem` does not ask.
  `orbstat` and `orbprofile` use the same module, so the same goes for them.
- Filenames are put together from the parts in the line table the way the binutils do it, so a file that the
  assembler recorded as `.` in directory `.` is still `././file.S`. It is not pretty, but it is what was there before.

Things that are different on purpose; the `-O` option has gone, since there is no objdump to pass options to, the
`OBJDUMP` environment variable is not looked at, and there is no longer a wait of a second while the ELF file is read.

## Making the test data again

```
$ python3 Tests/orbtop/test_orbtop.py --orbtop build/orbtop --images Tests/orbmortem/data --data Tests/orbtop/data --make
```

This writes the address lists, for which `arm-none-eabi-objdump`, `-readelf` and `-addr2line` have to be on the path,
and then the expected output from whatever `orbtop` does at the time. That is only a sensible thing to do when what it
does is known to be right, so look at the difference before committing it.

## What is not covered

- Reading from a socket. Every stream comes from a file.
- More than one reporting interval in a run, other than in the test that replaces the ELF file.
- The colours. Everything is run with `-M`.
- Images for anything other than Arm Thumb.
