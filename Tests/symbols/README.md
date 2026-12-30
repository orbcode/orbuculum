# Symbol module tests

`orbtop`, `orbstat` and `orbprofile` all get their symbols from `Src/symbols.c`, which numbers the files and
functions that the ELF loader finds and says what sort of instruction is at an address. This test looks up every
instruction of the five test images with it, every other address in their code, and a few that are nowhere near.

```
$ meson test -C build symbols-lookup
```

`symlook` is the tool that does the looking up, and the top of `symlook.c` says what it prints. Two things are checked;

1. The file, function and line of every instruction have to be what objdump and addr2line gave for it. Those are in
   the lists of addresses that the `orbtop` tests keep, and `Tests/orbtop/README.md` says how they are made.
2. Everything that came back has to be the same as `data/<image>.expected.gz`. That includes the size of each
   instruction, whether it is a jump, a call or a return, and where it goes to.

The second of these is the only test that `orbprofile` has of what it is given, because `orbprofile` is not finished
and cannot be run over a capture yet. The expected output was compared with what the module gave when it read a
listing from objdump. For every instruction of every image the size, the code, the three flags and the destination
were the same. What was different;

- Data in the code (literal pools and tables) used to have no instruction at all, and now has whatever its bytes
  look like. Nothing executes it.
- `svc` used to be given its own number as a destination, which was the listing being misread. It has none now.
- The line numbers and filenames that the old module lost, which are listed in `Tests/orbtop/README.md`.

To make the expected output again, add `--make` to the command that `meson test -v` shows.
