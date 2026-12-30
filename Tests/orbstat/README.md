# orbstat tests

`orbstat` makes a call graph and a profile from function entry and exit events that the target sends on an
Instrumentation Trace Macrocell (ITM) channel. This test makes up a stream of 1512 such events for each of the five
test images, nested up to a dozen deep, runs `orbstat` over it and checks both of the files that it writes.

```
$ meson test -C build orbstat-output
```

The images and the lists of their addresses are the ones that the `orbtop` tests use, and `Tests/orbtop/README.md`
says what they are. There are three checks, as there are for `orbtop`;

1. **Against expected output**, which is in `data/<image>.expected.gz`. The profile is compared with its numbered
   handles written out as names, because how they come to be numbered is of no interest to anything that reads it.
2. **Against the binutils.** Every address in the profile has to have the file, function and line that objdump and
   addr2line gave for it, and the count that the stream gives it. The graph has to be the calls that were made.
3. **Against another build**, with `--reference`, where every record that differs has to be accounted for.

The third check was run against the last build that read its symbols from objdump. Every difference was one of those
that are listed for `orbtop`; a line number where there had been a 0, a filename where there had been `No Source`,
and addresses that the old build did not know. One thing follows from the last of those. An event with an address
that is not known is thrown away whole, so the old build did not count the other end of it either.

## Something that the test found and did not fix

The profile does not have all of the calls in it. The graph is written first, and sorting the calls for that leaves
the profile starting part of the way down the list. It was like that before the symbols were changed, so it has been
left alone, and the test only asks that the calls that are in the profile were really made.
