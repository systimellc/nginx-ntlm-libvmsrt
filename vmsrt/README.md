# VMSRT – an OpenVMS run-time for Linux: memory and strings

Copyright (C) Bruli, 2026. Licensed under the GNU Lesser General Public License, version 2.1 or (at your option) any later version; see `COPYING.LESSER`.

A C library that reproduces OpenVMS RTL routines on Linux. **This copy** is
what the nginx module of the project nginx-ntlm-libvmsrt uses it for:
secure handling of memory and of strings - zones, descriptors, `STR$`,
`OTS$` and the block moves. It comes from VMSRT 0.4.0 of the Open Office
Online Server repository (`base/vmsrt`, commit `860a89c`);
[How this copy differs from its source](#how-this-copy-differs-from-its-source)
has what is changed here.

| Area | Routines |
|---|---|
| Copy and fill | `LIB$MOVC3`, `LIB$MOVC5` |
| Named zones | `LIB$CREATE_VM_ZONE`, `LIB$DELETE_VM_ZONE`, `LIB$RESET_VM_ZONE`, `LIB$VERIFY_VM_ZONE`, `LIB$FIND_VM_ZONE`, `LIB$SHOW_VM_ZONE`, `LIB$GET_VM`, `LIB$FREE_VM`, `LIB$GET_VM_64`, `LIB$FREE_VM_64`, `LIB$GET_VM_PAGE`, `LIB$FREE_VM_PAGE`, `VRT$VM_CHECK`, `VRT$ZONE_CHECK_NX`, `VRT$ZONE_STATS` |
| Descriptors | `descrip.h` (S, D, VS, Z, SD, P, A, NCA, DSC64), `VRT$ARRAY_INIT/ELEM/BOUNDS/COUNT/ITERATE/SECTION/COPY/ALLOC/FREE` |
| STR$ | `ANALYZE_SDESC`, `GET1_DX`, `FREE1_DX`, `COPY_DX`, `COPY_R`, `APPEND`, `PREFIX`, `CONCAT`, `LEFT`, `RIGHT`, `POS_EXTR`, `LEN_EXTR`, `POSITION`, `FIND_FIRST_IN_SET`, `FIND_FIRST_NOT_IN_SET`, `UPCASE`, `TRIM`, `COMPARE`, `COMPARE_EQL`, `CASE_BLIND_COMPARE`, `DUPL_CHAR`, `REPLACE`, `ELEMENT`, `TRANSLATE`, `MATCH_WILD` |

## Naming

All public names follow `FAC$NAME`: a three-letter facility plus `$` is
reserved (`LIB$`, `STR$`, `OTS$`, `DSC$`, `SS$_` …).
Extensions without an OpenVMS counterpart are called `VRT$`, internal
routines `VRT$$`.

Every routine exists twice as a real linker symbol: in lower case
(`lib$get_vm`, as usual in VMS C) and in upper case (`LIB$GET_VM`) as an
alias, so that a program can call either form. C code also gets upper-case
macros. This copy has 55 public routines, that is 110 such symbols.

## LIB$MOVC3, LIB$MOVC5 and LIB$MOVC5_64

```c
unsigned int lib$movc3(const unsigned short *length, const void *source, void *destination);
unsigned int lib$movc5(const unsigned short *source_length, const void *source,
                       const char *fill, const unsigned short *destination_length,
                       void *destination);
unsigned int lib$movc5_64(const struct dsc64$descriptor *source, const char *fill,
                          const struct dsc64$descriptor *destination);
```

The RTL forms of the VAX instructions: all arguments by reference, lengths
are unsigned words (0 to 65535). `LIB$MOVC5` copies
min(source length, destination length) bytes and fills the rest of the
destination with the fill byte; a source length of 0 is a pure fill.
Overlapping source and destination are allowed in both directions: the
result is as if the whole source had been read before the first byte is
written, as the VAX architecture defines it. Missing arguments return
`LIB$_WRONUMARG`; a NULL address with a non-zero length returns
`SS$_ACCVIO` instead of faulting.

`LIB$MOVC5_64` is `LIB$MOVC5` for data a word cannot count. Source and
destination are **64-bit descriptors** (DSC64$, class S, Z or SD), so their
lengths are quadwords and travel with their addresses - no address with a
length beside it, which a caller could take from another buffer. The same
overlap rule, the same fill (a fill byte of 0 zeroes the rest of the
destination), a source of length 0 the same pure fill - in one call for
every length. A descriptor without the 64-bit marks (MBO 1, MBMO -1), or
of another class, is refused (`LIB$_INVSTRDES`): a 32-bit descriptor
passed by mistake is not read as a 64-bit one. OpenVMS has no routine of
that name:
it is an extension, named after the routine it extends in the pattern of
`LIB$GET_VM_64`, and the one exception to the `VRT$` rule above. MOVC5 has
not been a machine instruction since the VAX - later systems run it as a
routine, and so does VMSRT - so the wider length costs nothing. Before
anything is written it also refuses a range that runs past the end of the
address space (`SS$_ACCVIO`; a length from a damaged descriptor would
otherwise wrap around to address 0) and, in a 32-bit build, a destination
longer than the address space (`LIB$_INVARG`).

### How the bytes are moved

One routine does the work for all three: `LIB$MOVC5_64`. `LIB$MOVC3` and
`LIB$MOVC5` make 64-bit descriptors of their addresses and lengths and call
it, as the internal helpers do; it checks the arguments and hands the move
and the fill to one internal routine, `move_fill` (`src/movc.c`). That
routine is C. It decides which way a move runs - the highest byte first
when the destination begins inside the source, the lowest byte first
otherwise - and moves, then fills.

For long blocks it uses the two instructions the x86-64 processor has for
exactly this work: `REP MOVSB` moves a block of bytes, `REP STOSB` stores
one byte into every byte of a block, and the processor runs both many
bytes at a time and sees to alignment itself. They are the only assembler
in the library: one instruction each, written inline (`block_move`,
`block_fill`), with no label and no jump, and with everything the compiler
has to be told about them explained where they stand. Inline rather than a
module for a macro assembler: the compiler then writes the entry and exit
code around them, and the same two lines serve GCC and clang.

A loop in C takes what the block instructions are slow at: fewer than 32
bytes (`MOVC_SHORT`), a source and a destination less than a cache line
apart (`MOVC_NEAR`, 64 bytes), and the move that has to begin with the
highest byte. `movc.c` records the measurements behind each limit next to
it. A build without the two instructions uses the loops for everything: a
processor other than x86-64, a compiler without GNU inline assembler, a
build with AddressSanitizer, ThreadSanitizer or
MemorySanitizer (they have to see every access to memory), and
`-DVRT_MOVC_PORTABLE`. `vrt$$movc_asm` tells the tests which of the two
they run, and `make test` runs the core test both ways.

What a call costs, in time-stamp ticks on the one processor it was
measured on (a Xeon with enhanced `REP MOVSB`/`STOSB`, fast short `REP
MOV` and fast short `REP STOSB`):

| one call                     |     GCC |   clang |
|------------------------------|--------:|--------:|
| `LIB$MOVC3`, 8 bytes         |      14 |       6 |
| 16 bytes                     |      23 |       7 |
| 32 bytes                     |      15 |      11 |
| 128 bytes                    |      15 |      11 |
| 256 bytes                    |      29 |      24 |
| 1024 bytes                   |      46 |      41 |
| 4096 bytes                   |      74 |      72 |
| 65535 bytes                  |    2900 |    2892 |
| `LIB$MOVC5_64`, 1 MiB        |   66201 |   53816 |
| fill, 16 bytes               |      14 |       8 |
| fill, 32 bytes               |      14 |      10 |
| fill, 256 bytes              |      26 |      22 |
| fill, 4096 bytes             |      55 |      51 |
| fill, 1 MiB                  |   38679 |   38510 |
| `LIB$MOVC5`, 20 bytes into 80 |      27 |      15 |
| lengths 1 to 40, changing    |      37 |      35 |
| lengths 1 to 200, changing   |      30 |      24 |
| up by 1 byte, 4096 bytes     |    1827 |     166 |
| down by 1 byte, 4096 bytes   |    1996 |     163 |

A block of 32 bytes or more that lies apart from its source is the block
instruction's work and costs about the same with both compilers. Below
that, within a cache line of the source, and where the move has to begin
with the highest byte (the last two rows), the loops in C decide: GCC
moves a byte at a time there, clang at -O2 turns the loops into moves of
16 bytes. A short call pays a few ticks for the two descriptors that
`LIB$MOVC3` and `LIB$MOVC5` make for `LIB$MOVC5_64`, which checks them.

**Every copy in VMSRT goes through `LIB$MOVC5` or `LIB$MOVC5_64`.** The library does not call
the C library's memory or string functions (`memcpy`, `memmove`, `memset`,
`memcmp`, `memchr`, `strlen`, `strcmp`, `strcpy`, `strstr`, …), and it
allocates only from its own zones (no `malloc`/`free`). Internally,
`vrt$$move` and `vrt$$fill` describe their memory with 64-bit descriptors
and make one `LIB$MOVC5_64` call each, for every length: in which order
the bytes of overlapping ranges are moved is decided in one place,
`move_fill` in `movc.c`. Comparisons and searches are plain byte loops
there.
**Nothing of the C library formats, parses or looks anything up for VMSRT
either.** What VMSRT says - the report of a program
error, the message about a damaged block, the lines of `LIB$SHOW_VM_ZONE` -
it puts together itself, in a line of fixed size (`vrt$$line` in
`vrt_int.h`: text, a number in decimal or hexadecimal), and hands to the
system with `write`. Its two settings are looked up in the environment
byte by byte (`environ`, not `getenv`), and `VRT$ZONE_CHECK_NX` reads the
kernel's table of mappings with `open`, `read` and `lseek` and takes its
lines apart with its own code.

What VMSRT takes from outside itself is the operating system's
interfaces, each listed with its reason in **`calls.txt`** (28 names:
`mmap`, `mprotect`, `write`, the locks of pthread, the unwinder for the
call stack of a report, `abort` ...), and what the compiler and the linker
add by themselves (**`toolchain.txt`**).

`movc.c` is compiled with `-fno-builtin` (and, with GCC,
`-fno-tree-loop-distribute-patterns`). Without it, both GCC and clang
recognise the fill loop and compile it into a call to `memset`. `make
check-syms` inspects the objects with `nm` and fails for every name they
take from outside VMSRT that is not on one of the two lists: a list of
what is allowed, so that a call nobody thought of is found as well.

Class S, Z and SD destinations of STR$ are filled in a single `LIB$MOVC5`
call: copy, truncate or pad with blanks is exactly its definition.

## Named zones

Every zone consists of areas mapped with `mmap` and
`PROT_READ|PROT_WRITE`, never with execute permission: every page carries
the NX bit.
A test jumps into zone memory and gets `SIGSEGV`, as it should.

- **Kernel name:** the zone name shows in `/proc/<pid>/maps`, as
  `[anon:VMS:<zone>]` (Linux ≥ 5.17 with `CONFIG_ANON_VMA_NAME`) or, where
  that is not available, as `/memfd:VMS:<zone>` through a private memfd
  mapping. Where the kernel knows `MFD_NOEXEC_SEAL`, the memfd is also sealed
  against execution. The kernel does not allow `$` in the name; it becomes
  `_` there. `VRT_ZONE_NAMING=memfd|none` forces one method.
- **Guard page:** every mapping VMSRT makes - a zone's areas, its control
  block, the pages of `LIB$GET_VM_PAGE` - is followed by a page that allows
  no access (`PROT_NONE`). No access rather than read-only: a read running
  past the end is the same fault as a write. The first byte past the end
  faults in the MMU - `SIGSEGV` - and nothing in VMSRT catches it: it is a
  fault in the program, and the process ends as with any other (its own
  fault report if it has one, else a core dump). `VRT$ZONE_CHECK_NX` asks
  the kernel (`/proc/self/maps`) whether each guard is still there, and the
  core test runs a write and a read into a guard in a child process, which
  must end by `SIGSEGV` at exactly the guard's first byte. The one exception: a zone with its own `get_page` routine
  gets its memory from that routine, without a guard page and with the
  routine's protection.
- **Algorithms:** `LIB$K_VM_FIRST_FIT` (boundary tags, immediate
  coalescing), `QUICK_FIT`, `FREQ_SIZES` and `FIXED` (lookaside lists on
  top).
- **Flags:** `GET_FILL0/1`, `FREE_FILL0/1`, `NO_EXTEND`, page limit,
  user-supplied `get_page`/`free_page`.
- **Sizes:** in pagelets (512 bytes), as on OpenVMS.
- **No `malloc`:** zone control blocks and the dynamic strings also live in
  named zones of their own (`STR$STRING_ZONE`, `DEFAULT_ZONE`).

### Header and trailer of every allocation

```
 Block:   | header 32 bytes | user data (requested bytes) | trailer 16 bytes | rest |
 Header:  block size+flags | zone id | magic | requested size | checksum
 Trailer: two canary words, directly behind the last requested byte
```

With an alignment above 32 bytes the header grows to the alignment.
Checksum and canaries are keyed with the block address and a random secret
per zone (`getrandom`, non-blocking; without entropy, address and time are
used). A copied or guessed header therefore fails the check.

A block that is not allocated carries a keyed sum of its own. A free block
ends with it, in front of the footer that repeats its size: a sum of the
secret, the block's address and its size. A block parked on a lookaside
list has it in its header: a sum of the secret, its address, its size and
its link to the block parked before it. Neither lies in the bytes a caller
had, so a free fill stays whole. A size or a link written over, or a free
block built in a caller's bytes, does not pass: who can only write cannot
make the sum.

The links of a free block are not in its sum. They are held by the form of
the list: neighbours name each other, the head has no node before it, and
the list ends at the last of the nodes the zone counts. Links written so
that the list is a ring, or ends early, are refused; `LIB$GET_VM` neither
walks without end nor loses the blocks behind the cut.

Header and trailer are checked in every memory routine once the block is
allocated, and an entry of a list before it is used:

- **`LIB$FREE_VM`:** the block itself and its neighbours. A damaged block is
  *not* freed (`LIB$_BADTAGVAL`); a size that does not match is refused with
  `LIB$_BADBLOSIZ`.
- **`LIB$GET_VM`:** the entry of the free list or of a lookaside list it
  is about to take - its place, its sum, for a free block the nodes it
  names - and the blocks at its two ends. All of it before the block is
  taken: a block next to damage is not handed out, and the lists stay as
  they were (`LIB$_BADTAGVAL`).
- **`LIB$VERIFY_VM_ZONE`:** every block (`LIB$_BADTAGVAL` or `LIB$_BADZONE`).
  Every entry of the free list and of the lookaside lists is examined as
  `LIB$GET_VM` examines it before its link is followed, and the length of
  the lists is bounded: a damaged entry gives `LIB$_BADZONE`, not a crash
  and not an endless loop.
- **`LIB$SHOW_VM_ZONE`:** lists damaged blocks, and of the free list the
  entries that pass that examination.
- **`VRT$VM_CHECK`:** checks a single block on request.
- **STR$ routines:** check every dynamic string (CLASS_D) before reading,
  changing or freeing it; a damaged one ends the process with a report
  (`LIB$_BADTAGVAL`, see [Program errors](#program-errors)).
- **Environment variable `VRT_VM_CHECK`:** `full` checks the whole zone on
  every `LIB$GET_VM`/`LIB$FREE_VM`; `abort` ends the process at the first
  damage with `%VRT-F-BADTAGVAL, zone "NAME": trailer of block 0x... damaged`
  (for development). It is read from the process's environment when a zone
  is made; a worker of nginx has only the variables nginx's `env` directive
  names (`env VRT_VM_CHECK=full;`).

An overrun by a single byte is detected (there is a test for it).

## Program errors

A descriptor that is not what a routine takes - a class or a data type it
does not read, a length without a pointer, a dynamic string whose block is
damaged or is not STR$'s, a varying string longer than its maximum - and a
required argument that is missing are errors of the **program**, not of the
data it works on. No status would make the result right, and going on would
act on memory nobody can vouch for. So VMSRT does not answer them with a
status: it writes a report and **ends the process** where the error is
found, so that the call stack and a dump show the code to be fixed. (On
OpenVMS these conditions are signalled; with no handler the image ends with
a traceback.)

Where: every STR$ routine, `LIB$MOVC5_64` (a descriptor that is no 64-bit
string descriptor; a missing argument is still `LIB$_WRONUMARG`, as LIB$
returns it on OpenVMS) and the `VRT$ARRAY_*` routines (no descriptor, a
class that is no array class, no dimensions - a descriptor has 1 to 255 -,
a descriptor `VRT$ARRAY_FREE` did not allocate). An address `LIB$MOVC3` or
`LIB$MOVC5` is given is an argument and still answered with a status, and
so is everything about the data.

The report (`vrt$$fatal`, `fatal.c` - a source of its own, which needs no
other source of VMSRT, so that a program that links only `movc.c` for
`LIB$MOVC5_64` has it too):

```
%STR-F-ILLSTRCLA, illegal string class - STR$COPY_DX: the class is no string class
-VRT-I-FIELDS, length 3, dtype 14, class 99, pointer 0x56498A06DE40
-VRT-I-FRAME, #0 0x5628942C7BE7 libvmsrt.so+0x58BE7 (str$copy_dx+0x47)
...
```

The first line is in the form of an OpenVMS message: condition, text,
routine, what is wrong. Then the descriptor's fields and the call stack
(module, offset and the symbol where there is one). It goes to the standard
error stream, and the process ends with `abort` (a core dump where
enabled). A program with a report of its own - a service that writes a
log - sets it with `VRT$SET_FATAL_HANDLER`; the handler gets the first
line, the descriptor and its form, and must not return (if it does, VMSRT
ends the process all the same). The descriptor module of this project
(`common/dsc.c`, `dsc_fault_init`) sets its own, so these reports come out
in the same form as its own, with its stack dump.

`VRT$STR_CHECK` answers whether STR$ can read a string, as a status and
without ending the process - for a program that checks its descriptors
itself and reports a bad one in its own way.

## Descriptors

Field names, class and type codes follow the OpenVMS Calling Standard. On
64-bit Linux, `dsc$a_pointer` and `dsc$a_a0` are native 64-bit pointers. The
compiler pads 4 bytes after `dsc$b_class`, so `$DESCRIPTOR` and positional
initialisation `{len, dtype, class, ptr}` work as usual.

**Arrays** (`DSC$DESCRIPTOR_A_TYPE(n)`, `DSC$K_A_SIZE(n)`):

- **CLASS_A** with multipliers, row or column major (`dsc$v_fl_column`).
- **CLASS_NCA** with byte strides.
- **`VRT$ARRAY_SECTION`:** makes an NCA view of an A or NCA array with any
  step (negative too). The view keeps the source's subscripts; column 3 of
  a row-major array, for example, is an NCA with stride 20.
- **`VRT$ARRAY_COPY`:** copies element by element in subscript order between
  any shapes with the same number of elements. The result is that of an
  array assignment: when source and destination overlap (for example
  `A(2:10) = A(1:9)`), the source goes through a temporary block of the
  default zone.
- **`VRT$ARRAY_ALLOC`:** allocates descriptor and data together in a zone.

## STR$

Supports S, Z, SD, D and VS (destination) and A, one-dimensional with
elements of one byte (source); the data type is text (`DSC$K_DTYPE_T`, for
a varying string also `DSC$K_DTYPE_VT`). Dynamic strings live in
`STR$STRING_ZONE`. `STR$UPCASE` and
`STR$CASE_BLIND_COMPARE` follow the DEC Multinational Character Set, as the
manual specifies for `STR$UPCASE`; umlauts and accented letters sit where
they are in ISO Latin-1. Unlike Latin-1, 0xF7 (MCS: œ) becomes 0xD7, and
0xF0/0xFE (reserved in MCS) stay unchanged.

If VMSRT finds a damaged neighbouring block while it allocates a string,
STR$ reports that finding (for example `LIB$_BADTAGVAL`) and not
`STR$_INSVIRMEM`, so a lack of memory and damage stay distinguishable.

What the routines do follows the *OpenVMS RTL String Manipulation (STR$)
Manual*: what they copy, what they answer for strings of no length, and the
alternate success they return when a position lies outside the string
(`STR$_ILLSTRPOS`), when a range is none or a length too long
(`STR$_ILLSTRSPE`) and when a length is negative (`STR$_NEGSTRLEN`). The
tests say which statements of the manual they check ("manual:"); the
examples the manual prints are among them.

**A descriptor that is no string STR$ reads or writes ends the process**,
in every routine, and so does a required argument that is missing: they are
errors of the program, not of its data (see [Program errors](#program-errors)).
That is: a class that is no string class (`STR$_ILLSTRCLA`), a data type
that is not text (`LIB$_INVSTRDES`), a length without a pointer or a string
past the end of the address space (`SS$_ACCVIO`), a dynamic string whose
block is damaged or is not STR$'s or whose length is not its block's
(`LIB$_BADTAGVAL`, `LIB$_BADBLOADR`, `LIB$_BADBLOSIZ`), a varying string
whose current length is above its maximum when it is read (`LIB$_INVSTRDES`
- the manual: it must not exceed it), an array that is not one-dimensional
with one-byte elements (`LIB$_INVSTRDES`), no descriptor (`SS$_ACCVIO`), a
missing required argument (`STR$_WRONUMARG`). On OpenVMS these conditions
are signalled. The class NCA, and an array as a destination, are string
classes of OpenVMS that VMSRT does not have yet; they end the process as
well, with a report that says so (`SS$_UNSUPPORTED`). `VRT$STR_CHECK` gives
the same answer as a status, without ending the process.

Differences from OpenVMS:
- **The errors of the data are returned, not signalled, because VMSRT has
  no condition handling yet.** OpenVMS also signals no memory
  (`STR$_INSVIRMEM`) and a string that is too long (`STR$_STRTOOLON`); here
  they are returned. Successes and warnings are returned as on OpenVMS.
  Test a status by its low bit (`$VMS_STATUS_SUCCESS`), not by its value.
- `STR$ANALYZE_SDESC` and `STR$ANALYZE_SDESC_64` return a condition value
  (always `SS$_NORMAL`: a descriptor they do not read ends the process). On
  OpenVMS their function value is the length. `STR$ANALYZE_SDESC_64` reads
  64-bit descriptors only.
- A dynamic string is checked before it is read (see above); OpenVMS reads
  it as it is.
- No NCA arrays, no arrays as destinations (see above). `STR$APPEND` and
  `STR$PREFIX` write to every class that can be written; on OpenVMS the
  destination must be dynamic or varying.
- `STR$CONCAT` expects a list terminated by `NULL`, because C has no argument
  count, and has no limit of 254 strings.
- Not there: the arithmetic on decimal strings (`STR$ADD`, `STR$MUL`,
  `STR$DIVIDE`, `STR$RECIP`, `STR$ROUND`), `STR$COMPARE_MULTI`,
  `STR$FIND_FIRST_SUBSTRING`, the other `_64` routines and the JSB entry
  points.

What the manual leaves open. VMSRT decides these as follows; they are the
places to hold against an OpenVMS system:
- An end position that is less than the start position: `STR$POS_EXTR` and
  `STR$LEFT` copy the null string. The manual has the status for it
  (`STR$_ILLSTRSPE`) and says that default values were used, not which.
- Two alternate successes apply at once: `STR$_NEGSTRLEN` comes before
  `STR$_ILLSTRSPE`, and that before `STR$_ILLSTRPOS`.
- A start position behind the string (the null string is copied) has no
  status of its own. `STR$POS_EXTR` returns `STR$_ILLSTRPOS` for the end
  position that is then behind the string as well, `STR$LEN_EXTR`
  `STR$_ILLSTRSPE` for a length above 0, `STR$RIGHT` `SS$_NORMAL`.
- `STR$LEFT` is done as `STR$POS_EXTR` with the start position 1: an end
  position below 1 returns `STR$_ILLSTRSPE`. The manual explains that status
  for `STR$LEFT` in other words than for `STR$POS_EXTR`.
- `STR$REPLACE` returns `STR$_ILLSTRSPE` for an end position that is less
  than the start position, and for nothing else; the manual names a second
  reason, a substring too long for the string, without a case for it. With
  a start position behind the string, the replacement follows the whole
  string.
- `STR$FIND_FIRST_NOT_IN_SET` with a string and a set of no characters
  answers 0.
- `STR$POSITION` takes a start position below 1 as 1; with one behind the
  string, a substring that has characters is not found (0).

## Build and test

```
make            # libvmsrt.a
make test       # all tests below
make check-syms # nothing taken from outside VMSRT but what calls.txt and toolchain.txt list
```

`make test` runs:

| Test | What it checks |
|---|---|
| `test/vrt_test` (`_plain` at -O2, `_O0`, and ASan/UBSan) | zones, array descriptors and strings, 139 checks in three builds (optimised, without optimisation, and with the sanitizers): what a zone refuses, header and trailer of every block, damaged links of the free list and of the lookaside lists (refused before they are followed), the proof from the kernel that no area can be executed and that a guard page follows each, class A and NCA arrays, `STR$` on class S, D and VS strings, and that a descriptor `STR$` does not read ends the process |
| `test/vrt_lists_test` (ASan/UBSan), `test/vrt_lists_test_O0` | the entries of a zone's lists and the dimensions of an array, 68 checks in two builds (with the sanitizers, and without optimisation): links, sizes and footers of free and parked blocks written over the way a write past the end of the block in front would, free blocks built in a caller's bytes, a sum copied or left behind, the end of an area, a free list made a ring or cut short - each refused, nothing stored where a link points, the lists as they were - and array descriptors of 32 and of 255 dimensions |
| `test/vrt_mem_test` (ASan/UBSan) | the block moves and what rests on them, 185 checks: MOVC (88 209 overlap cases against a reference; every way a block can be moved or filled), moves beyond 65 535 bytes, zones under threads, what `STR$` and the byte routines answer, the report of every kind of program error (each in a child that has to end by it), and writes into guard pages |
| `test/vrt_mem_test_lib`, `test/vrt_mem_test_O0` | the same test without a sanitizer, so that long blocks go through `REP MOVSB` and `REP STOSB` as they do in the library: linked with `libvmsrt.a` as it is built, and compiled without optimisation |
| `test/ots_sdesc64_test_O0`, `_O2` | `OTS$MOVE3/MOVE5`, `STR$ANALYZE_SDESC_64`, and that `STR$` reads a 32-bit descriptor as one whatever its padding holds |
| `check-syms` | `nm` of every object: each name taken from outside VMSRT is listed with its reason in `calls.txt` or `toolchain.txt`; no memory, string, formatting or parsing routine of the C library is |

The tests need no privilege and no network.

The sanitizer builds are compiled with `-fno-sanitize-recover=undefined`:
what the undefined-behaviour sanitizer finds ends the test with a failure,
as an address error does. Without it a finding is one line among a
thousand and the test passes - a word read through a pointer to an odd
address gives the right result on x86-64, and nothing failed.

The Makefile always appends `-fPIC -pthread` (`override`), even when
`CFLAGS` is given on the command line, for example with the hardening flags
of `dpkg-buildflags`: the archive ends up in a shared object (the nginx
module), and `__thread` variables without `-fPIC` could not be linked there.

The user of VMSRT here is the nginx module (`../nginx`): its configuration,
its per-request state, its binding records and the nodes of its tree are
blocks of four zones, checked when they are given back; the library is
linked privately into the module (`--exclude-libs`).

## Where STR$ answers differently than in VMSRT 0.4.0

The STR$ routines are held against the *OpenVMS RTL String Manipulation
(STR$) Manual*, and program errors end the process. A program written
against VMSRT 0.4.0 has to know these:

| Routine and case | Was | Is |
|---|---|---|
| Every STR$ routine: a descriptor that is no string it reads or writes, a missing required argument | a status (`STR$_ILLSTRCLA`, `LIB$_BADBLOADR`, `SS$_ACCVIO`, `STR$_WRONUMARG` ...) | the process ends with a report (see [Program errors](#program-errors)) |
| `STR$COMPARE`, `STR$CASE_BLIND_COMPARE`: such a string | 0, "equal" | the process ends |
| `STR$COMPARE_EQL`: such a string | 1 | the process ends |
| `STR$POSITION`, `STR$FIND_FIRST_IN_SET`, `STR$FIND_FIRST_NOT_IN_SET`: such a string | 0 | the process ends |
| A data type other than text; an array that is not one-dimensional with one-byte elements | read | the process ends |
| A varying string read whose current length is above its maximum | read as its maximum | the process ends |
| A class S string with a length and no pointer; a varying string without its length word | read as the empty string | the process ends |
| `LIB$MOVC5_64`: a descriptor that is no 64-bit string descriptor, a length without a pointer, a range past the end of the address space | `LIB$_INVSTRDES`, `SS$_ACCVIO` | the process ends; a source longer than the address space is no longer cut |
| `VRT$ARRAY_*`: no descriptor, no array class, no dimensions; `VRT$ARRAY_FREE` of an array it did not allocate | `SS$_ACCVIO`, `SS$_BADPARAM`, `LIB$_BADBLOADR` | the process ends |
| `STR$_NORMAL` | 1 (the value of `SS$_NORMAL`) | `0x00248001`, facility 36 |
| `STR$POSITION`: a substring of no length | the start position, however large | the smaller of the start position and the length + 1 |
| `STR$FIND_FIRST_NOT_IN_SET`: a set of no characters | 1 | 0 |
| `STR$FIND_FIRST_NOT_IN_SET`: a string of no characters | 0 | 1 |
| `STR$POS_EXTR`, `STR$LEFT`: an end position less than the start position | no status of its own | `STR$_ILLSTRSPE` |
| `STR$LEN_EXTR`: a length that reaches behind the string | `STR$_ILLSTRPOS` | `STR$_ILLSTRSPE` |
| `STR$LEN_EXTR`: a start position below 1 | what lies in the string of start to start + length - 1 | length characters from position 1 |
| `STR$REPLACE`: an end position less than the start position | the replacement put in at the start position, nothing taken out, no status of its own | the part of the source between the two positions is there twice, `STR$_ILLSTRSPE` |
| `STR$TRIM`: resultant-length | the trimmed length - also when the string was cut, and when nothing was stored | the destination's size when the string was cut; not written when nothing was stored |

Not changed and still different from OpenVMS: see "Differences from
OpenVMS" and "What the manual leaves open" under [STR$](#str).

## How this copy differs from its source

The source is VMSRT 0.4.0 of the Open Office Online Server repository. This
copy holds its routines for memory and strings, for Linux.

Changed in this copy:

- **The zone allocator examines an entry of its lists before it uses it**
  (`fnode_ok`, `la_ok`, `neighbours_ok` in `src/vm_zone.c`): a free and a
  parked block carry a keyed sum, the free list is held to its form, and a
  block is examined where it lies before it is taken. A damaged entry is
  reported, not followed, and `LIB$GET_VM` answers it with
  `LIB$_BADTAGVAL`.
- **An array descriptor has 1 to 255 dimensions**, all that `DSC$B_DIMCT`
  holds.
- **`LIB$VERIFY_VM_ZONE` and `LIB$SHOW_VM_ZONE` follow no link they have
  not examined.** A link to an odd address inside the zone is found; the
  test runs in a build without optimisation as well, so that "no fault"
  does not rest on what an optimiser leaves out.
- **STR$** answers as the table above says.
- **No formatting, parsing or lookup routine of the C library is called**
  (*Every copy in VMSRT...* above). Three things behave differently for
  it, all in what VMSRT prints: addresses in the lines of
  `LIB$SHOW_VM_ZONE` and in the message about a damaged block are written
  as `0x` and upper-case digits, as the report of a program error writes
  them; those lines go to the standard output with `write` and wait in no
  buffer of the C library; and `LIB$SHOW_VM_ZONE` returns the failure
  status of its action routine and gives it no further line.
- `make check-syms` is a list of what is allowed (`calls.txt`,
  `toolchain.txt`), and the test of the memory routines is
  `test/vrt_mem_test.c`.
