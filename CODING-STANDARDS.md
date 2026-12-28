# Coding standards

The coding standards of this project (nginx-ntlm-libvmsrt): 21 rules, the
reasons for them, and where each part of the project stands.

The rules and their numbers are those of the Open Office Online Server and
its base library (github.com/systimellc/Open-Office-Online-Server, commit
`860a89c`, 21 Dec 2026). The text below is written for this project: its
examples are the nginx module. The project is built for Linux only.

The checks that enforce them and the modules they build on come from there
as well:

| here | there | what it is |
|---|---|---|
| `standards/tools/fnheader.py` | `base/tools/fnheader.py` | function headers (rule 3), descriptor and control-block checks written into the code (rules 15, 19) |
| `standards/tools/standards.py` | `base/tools/standards.py` | how the checks read `standards.json` |
| `standards/test/check_dsc.py` | `base/test/check_dsc.py` | strings as descriptors (rules 4 to 8), control blocks (19) |
| `standards/test/check_jumps.py` | `base/test/check_jumps.py` | jumps (rule 17) |
| `standards/test/check_calls.py` | `base/test/check_calls.py` | nothing of the C library but listed system calls (rules 11, 18) |
| `standards/test/check_buffers.py` | `test/check_buffers.py` | no subscript and no pointer arithmetic outside the accessors (rule 21) |
| `common/dsc.c`, `common/dsc.h` | `base/src/common/dsc.{c,h}` | `DSC_IN`, `BLK_IN`, `PROGRAM_ERROR_IF`, the report of a program error, `mem_move`/`mem_fill`/`mem_eq`, `dsc_view`, `dsc_put`, `dsc_z` |
| `common/dscacc.h` | `src/common/dscacc.h` | the accessors of rule 21: every byte, element and character by offset or index through its descriptor |
| `standards.json` | (the program's own) | where the checks look in this project, and every exception with its reason |

## Running the checks

```
make check        # all of them: headers, descriptors, jumps, raw access to memory,
                  # the C library calls of every source, what VMSRT and the
                  # linked module take from outside themselves
make test         # every test suite: VMSRT, the nginx module, the scripts
```

`make check` needs python3 and clang 16 or later (rule 21 is checked with
clang's `-Wunsafe-buffer-usage`); it fails without clang rather than skip
the check. `tools/install-prereqs.sh --checks` installs both.

## Where this project stands

| rule | nginx module (`nginx/ngx_http_upstream_ntlm_module.c`) |
|---|---|
| 1 English | yes |
| 2 comments say why | yes |
| 3 function headers | yes, checked |
| 4-8 descriptors | yes, checked |
| 9 descriptors zeroed whole | yes (`dsc_view`, `arr_view`) |
| 10 memory from VMSRT zones | yes: configuration, per-request state, binding records and the nodes of their tree are blocks of four zones; nothing of the module lies in a pool of nginx |
| 11 no C library for memory/strings | yes, checked - in the module, in `dsc.c`, in VMSRT and in the module as it is linked |
| 12 aligned access | yes: a node of the tree is an array of 64-bit words reached by index; a socket address is copied through its descriptor (`wr_set`); no structure is laid over a buffer |
| 13 lengths checked where used | yes |
| 14 every status checked | yes |
| 15 descriptor parameters validated | yes, written by fnheader (`DSC_IN`, `ARR_IN`) |
| 16 safe before fast | yes (the keys of a node are looked at one after the other) |
| 17 no jumps on the normal course | **whole rule**, checked |
| 18 system calls on the list | yes, checked: the module's two (`nginx/calls.txt`), the fault report's (`common/calls.txt`), VMSRT's (`vmsrt/calls.txt`), the toolchain's (`vmsrt/toolchain.txt`) |
| 19 control blocks | no structure of the module holds a descriptor, so it has no control block |
| 20 program errors end the process | yes |
| 21 no subscripts or pointer arithmetic | yes, checked (all five builds) |

"Checked" means `make check` fails when the rule is broken. Rule 17 holds in
full (`standards.json`, "strict"): no `continue`, no `break` out of a loop,
and the returns that leave a function early are failures - 17 in the
module, each looked at and counted, so that one more fails the check
(`python3 -I standards/test/check_jumps.py --config standards.json --list
nginx/ngx_http_upstream_ntlm_module.c` names them). Rule 21 holds as well
(`standards.json`, "check_buffers"): clang finds no raw access to memory in
the module. It is not applied to `common/dsc.c` and to VMSRT, which come
from that repository - the descriptor module and the allocator are where an
address and a length are put together in the first place.

Rules 11 and 18 are checked twice: every source against its own list of
what it may take from outside (`make check-calls`, `make check-syms`), and
the module as it is linked (`make check-linked`), a check that does not ask
who wrote a source: every name the linked module takes from outside itself
is nginx's own or stands on a list with its reason.

---

## Strings and memory

An nginx worker is meant to run for months without a restart. In the 1980s that was usual: systems ran for ten years, on
operating systems that handed out memory in zones - OpenVMS among them,
where VMSRT's routines come from. Two faults end a long life sooner than
anything else: memory that is overwritten past the end of a buffer, and
memory that is lost a little at a time until there is none left. The
strategy against both takes up what those systems did, made stricter, and
is one of the reasons for the whole design: every byte the program
allocates comes from a **memory zone** (VMSRT, `LIB$GET_VM` in a zone made
with `LIB$CREATE_VM_ZONE`), never from the C library.

- **Buffer overflows are detected, not trusted to luck.** VMSRT frames
  every block with a header (its size, its zone, a checksum keyed with a
  random secret of the zone and the block's address) and a trailer of
  two keyed check words directly after the bytes asked for. Every call
  that touches a block checks it and its neighbours; with
  `VRT_VM_CHECK=full` every call checks the whole zone. A write one byte
  past the end is found at the next call, returned as a VMS status
  (`LIB$_BADTAGVAL`), and the damaged block is not touched - instead of
  corrupting something else silently and crashing somewhere later. A
  zone's memory is its own mapping, never executable, with a guard page
  behind every area (and behind every other mapping of VMSRT): an overflow
  cannot plant code there or run on into memory that is not the zone's
  (`vmsrt/src/vm_zone.c`, "Why this design"). The guard allows no access
  at all - not read-only: a read running past a buffer is the same fault
  as a write. The first byte written or read behind the end faults in the
  processor's page translation, an ordinary segmentation fault: it is
  reported with its stack and ends the process (rule 15), never caught and
  survived - it is a fault in the program, to be fixed.
- **Leaks are bounded by lifetimes that are not the module's to forget.**
  Memory belongs to a zone, and every block to something of nginx's that
  ends: the nginx module keeps one zone for each kind of block (the
  configuration, a request's state, a binding record, a node of the tree
  of binding records), and a block is given back by a cleanup of the pool
  of the configuration, the request or the client connection it belongs
  to - nginx's own lifetimes end it. A node of the tree goes back when
  the tree no longer needs it, and the tree is gone with its last record.
  The tests count what the zones still hold when the last connection is
  gone (`test/test_ngx.c`) and fail for every block that is left.

The descriptors below do the rest: the length of every string and every
piece of data travels with its address, so a callee cannot read or write
past what its caller owns in the first place.

Every string is a VMS descriptor (`struct dsc$descriptor`, from VMSRT's
`descrip.h`) handled with the STR$ routines, called directly
(`str$copy_dx`, `str$concat`, `str$position`, `str$compare_eql` ...), and
every status is checked wherever it changes what the program does:

- constants are `static const $DESCRIPTOR(name, "text")` - at the top of a
  file when several functions use them, inside the function otherwise;
- strings a program builds are class D (`$DESCRIPTOR_D(name)`), allocated
  by STR$ in its own zone, where every block carries guard words that STR$
  checks before it reads, writes or frees the string (the module builds
  none: it compares what nginx hands it);
- values taken out of other memory are class S views (`dsc_view`,
  `dsc_part`): a word of a directive in nginx's configuration, the value
  of the Authorization header. A view is only ever a source, never a STR$
  destination.

A string goes from one function to another as a descriptor, by reference -
never as its `dsc$a_pointer` with a length beside it. The length then
travels with the address and a callee cannot read or write past what its
caller owns; a piece of a string is passed as a view (`dsc_part`), which is
clamped to the string it is cut from. `dsc$a_pointer` itself is left to two
kinds of code (`common/dsc.h`, "a string's bytes"):

- the routines that implement strings and the accessors (`dsc.c`,
  `dscacc.h`): a character of a string is reached through `ch_at` and
  `ch_put`, which hold the index against the length (rule 21);
- a call into something that knows no descriptors: the operating system
  and nginx. Where the callee takes a length (`write` in the fault
  report, nginx's `%*s` for the name of a zone), it is given the
  descriptor's. Where it wants a C string, the pointer is handed out by
  an accessor that **checks** the terminating NUL: `dsc_z` for a string
  built to end in one, `dsc_zk` for a `$DESCRIPTOR` constant. A string
  that fails the check is replaced by an empty one - the callee fails on
  an empty name; it does not read on through memory. (The module has no
  such call of its own.)

A descriptor's length is a word: a string holds at most 65535 bytes. What
is not a string but data - a socket address, the words of a node of the
tree - is **not** passed as an address with a length beside it
either. It is described by a **64-bit descriptor**
(`struct dsc64$descriptor`, DSC64$ in the OpenVMS Calling Standard;
`common/dsc.h`, "data past 65535 bytes") and goes by reference like any
string:

- views (`dsc64_view`, `dsc64_part`, `dsc64_of`) describe memory somebody
  else owns; a part is clamped to what it is cut from;
- the type says the form: `struct dsc$descriptor *` is a string, for STR$;
  `struct dsc64$descriptor *` is data, for the `dsc64_` routines and the
  accessors of `dscacc.h`. A piece that is a string value becomes a 32-bit
  view (`dsc64_text`), refused if it is longer than a string. VMSRT's STR$
  routines do not tell the two forms apart by looking at the descriptor,
  as OpenVMS does: on this port a 32-bit descriptor has compiler padding
  where the 64-bit form has its mark, and a one-character string with -1
  left in that padding was read as a 64-bit descriptor - found by fuzz
  tests (`vmsrt/src/str.c`, `src_of`);
- reads and writes at an offset are checked against the descriptor
  (`rd_le32`, `wr_set`, ... of `dscacc.h`; `dsc64_get`, `dsc64_put`);
- memory the program allocates for data comes from **`LIB$GET_VM` in a
  VMSRT zone** and goes back through `LIB$FREE_VM` with the length it was
  allocated with - never from the C library. VMSRT puts a checked header
  and trailer around the block and verifies the zone, so a write past the
  end of a record or a node is found by the allocator.

Every copy goes through `LIB$MOVC5` (directly, or inside STR$) or, for
data, through `LIB$MOVC5_64` (via `mem_move` and `mem_fill`).
`LIB$MOVC5_64` is VMSRT's MOVC5 for lengths a word cannot count: MOVC5 has
not been a machine instruction since the VAX, so VMSRT emulates it, with
source and destination as **64-bit descriptors** - the length travels
with the address here too - and with MOVC5's rules: the result is as if
the whole source were read before the first byte is written, so source
and destination may overlap in either direction, and the rest of the
destination is filled with the fill byte (0 zeroes it; a source of length
0 is a pure fill). It also refuses a range that runs past the end of the
address space before it writes anything. The rule for overlapping ranges
is kept once, in one routine of `vmsrt/src/movc.c`, which `LIB$MOVC3` and
`LIB$MOVC5` reach through `LIB$MOVC5_64` as well. On x86-64 that routine
hands long blocks to the processor's own block instructions - `REP MOVSB`
moves, `REP STOSB` fills - written as two lines of inline assembler; what
is short, lies within a cache line of its source, or has to be moved
highest byte first stays a byte loop in C, and so does every decision
(`vmsrt/README.md`, "How the bytes are moved", has the measurements).

No C library memory or string function is used: no `memcpy`, `memset`,
`strlen`, `malloc` ... in `nginx/` or `common/`. Compilers turn byte loops
back into such calls (GCC does it at -O2 for a `strlen`-style loop, clang
for a fill loop), so all code is compiled with `-fno-builtin`.

The check is not "none of these names" but "nothing of the C library
except what is listed, with the reason". `standards/test/check_calls.py`
(`make check-calls`) takes every function the C library exports and fails
for each one an object calls that is not on the list of that object's
owner, with gcc and clang, at -O2 and -O0. There are three owners and
three lists, each line a name and its reason: `nginx/calls.txt` (the
module: one system interface, `recv` with `MSG_PEEK` on a parked
connection, and `errno` after it), `common/calls.txt` (the descriptor
module: the system calls of its fault report) and `vmsrt/calls.txt`
(VMSRT: the mappings of its zones, their locks, `write` for what it says,
the environment); `vmsrt/toolchain.txt` has what a compiler and a linker
add by themselves. A list of forbidden names only catches what somebody
thought of.

And the objects are not the last word: `make check-linked` links the
module, `dsc.c` and VMSRT into one shared object, as nginx loads it, and
fails for every name that object takes from outside itself which is not
nginx's own and stands on none of the lists - whichever source it came
from, and whether it is the C library's, the compiler's or the loader's.
`tools/build-nginx-module.sh` makes the same check on the module it has
really linked, before it packages it.

Memory that is not the program's has its owner named where it is
received, and goes back the owner's way: a request, a connection, a pool
and the upstream's peers are nginx's - the module frees nothing of
nginx's itself, and what nginx allocates in a pool when the module
registers a cleanup there (the cleanup's own record) is nginx's. The list,
and why one allocator, is in `common/dsc.h` ("Memory").

## Coding standards

The rules the code in `nginx/` is written to. Each says where it is
spelled out and, where a tool can check it, which one does. The section
above gives the reasons at length; this is the list.

**1. Language.** C on VMSRT. Code, comments and documentation are in
English only.

**2. Comments say why.** A comment explains why the code is the way it
is - the constraint, the failure it prevents, the measurement behind a
number - and not what the next line does. A comment is checked against
the code it stands at when it is written and when that code changes: a
comment that is wrong is a fault like a wrong line of code.

**3. Function headers.** Every function of the nginx module, of the
descriptor module and of VMSRT carries a header in this form:

```c
/*
* Function: ngx_ntlm_bt_upper
*
* Description: The number of keys of the node nd that are not greater than the
*              key (conn, ups). In an inner node that is the index of the child
*              whose range holds the key; in a leaf the place the key would be
*              put at, and the key itself, if the leaf has it, is the one
*              before that place. The keys of a node are few (2T - 1) and lie
*              side by side: they are looked at one after the other.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       nd         dsc$descriptor_a *  const           IN
*       conn       uint64_t            -               IN
*       ups        uint64_t            -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_bt_upper(const struct dsc$descriptor_a *nd, uint64_t conn, uint64_t ups)
```

The Description and the Change history are written by hand: what the
function does and returns, and a line for every change - the date, the
designer (who designed the change), the coder (who wrote the code) and
what was changed. The history stays in the source, at the function, where
whoever reads the function sees it. `make check` fails on a history line
without these four columns. The rest is a statement about the code, and a
statement about code that is written by hand is wrong the first time the
code changes and the comment does not - so `standards/tools/fnheader.py`
derives it, and `make check` fails when a header no longer matches its
function:

- *Parameters*: the type as declared (`struct` left out), `const` or
  `volatile` of what a pointer points to (of the value itself for a
  parameter passed by value), and the direction. **IN**: the function only
  reads it. **OUT**: the first thing the function does with it (a test for
  NULL aside) is to write it - it makes the value, the caller's variable
  need hold nothing yet (`dsc_view`, `mem_fill`, an empty class D string
  filled by STR$). **IN/OUT**: it reads what the caller gave and changes
  it.
- *Side effects*: what the function changes beyond its parameters and its
  return value - file-scope variables by name, memory of a parameter given
  back, files, pipes and sockets written, processes started or ended,
  callbacks called, the process stopped on an invalid descriptor -
  directly and, marked "Through ...", by the program's functions it calls.
  Memory taken from and given back to a VMSRT zone is not listed: that is
  the library's state, the same for every caller. VMSRT's own functions
  are described within VMSRT; their effects are not repeated in the
  program's headers.

`python3 -I standards/tools/fnheader.py --config standards.json --write`
(from the root of the project) writes the headers and the checks of rule
15 after a change, and adds a header to a new function, with a history
line naming the day, `--designer` and `--coder` (by default Bruli, who
designs, and Claude, who codes), taking its description from the comment
above it or from the comment at its prototype; `--check` is what `make
check` runs.

**4. Strings are descriptors.** Every string is a `struct dsc$descriptor`
handled by the VMSRT STR$ routines; constants are
`static const $DESCRIPTOR(name, "text")`, strings the program builds are
class D, values taken out of other memory are class S views (`dsc_view`,
`dsc_part`), which are never a STR$ destination. No string constant is a C
array. (`common/dsc.h`; checked by `standards/test/check_dsc.py`.)

**5. A string is passed as its descriptor, by reference** - never as
`dsc$a_pointer` with a length beside it. A descriptor's pointer is taken
out only by the routines that implement strings and the accessors
(`dsc.c`, `dscacc.h`) and at a call into something that knows no
descriptors (the operating system, nginx). A place to write characters
to is passed the same way: a function that is to fill a field takes the
field's descriptor and stores through `dsc_put` or `ch_put`, which check
the place - not a `char *` whose length the caller knows and the callee
believes. (Checked by `standards/test/check_dsc.py`, for `const char *`
and `char *` parameters alike; the one function that takes a C string
because nginx hands one over - `ngx_ntlm_z_is` for a module's name - is
listed with its reason in `standards.json`, "cstr_ok".)

**6. Calls into the system and nginx.** A callee that takes a length is
given the descriptor's own. A callee that wants a C string is given the
pointer by an accessor that checks the terminating NUL - `dsc_z`,
`dsc_zk` - and gets an empty string if the check fails. A callee that
takes an address and no length at all is given the address of a block
that is declared with exactly the length it reads or writes (`recv` with
`MSG_PEEK` gets one byte: a `char`).

**7. Data is a 64-bit descriptor** (`struct dsc64$descriptor`), passed by
reference like a string, and never an address with a length: socket
addresses, the bytes of a node. No function of the program
takes an address followed by a length, except the listed routines that
make descriptors and the doors where memory arrives from outside.
(`dsc.h`, "data past 65535 bytes"; checked by
`standards/test/check_dsc.py`, whose list of exceptions, each with its
reason, is `standards.json` - empty for the module.)

**8. The type says the form of a descriptor.** `struct dsc$descriptor *`
is a 32-bit string and goes to STR$; `struct dsc64$descriptor *` is 64-bit
data and goes to the `dsc64_` routines and the accessors. No routine
decides by looking into a descriptor which of the two it was given: on
this port a 32-bit descriptor has compiler padding where the 64-bit form
has its mark. (`vmsrt/src/str.c`, `src_of`.)

**9. A descriptor is zeroed as a whole before its fields are set**
(`dsc_view`, `dsc_init`), so the padding between its class and its pointer
holds no leftovers.

**10. Memory comes from VMSRT zones** - `LIB$GET_VM` / `LIB$FREE_VM` and
STR$ - and from nothing else, and goes back with the length it was
allocated with. The module's configuration is in a zone the master makes,
a worker's request state, binding records and tree nodes in the worker's
zones; memory that belongs to nginx (a pool, a request, a connection) is
nginx's and goes back through nginx's own function. A cleanup that gives a
block back is registered with a size of 0, so that nginx allocates its own
record for it and nothing of the module's.

**11. No C library for memory or strings.** No `memcpy`, `memset`,
`strlen`, `malloc`, `printf` ... in `nginx/` or `common/`; copies and
fills go through `LIB$MOVC5` (inside STR$) or `LIB$MOVC5_64` (`mem_move`,
`mem_fill`). No aggregate is zero-initialised with `= { 0 }` and no
structure larger than 32 bytes is copied by assignment, because compilers
turn both into `memset` / `memcpy` calls. The same holds inside VMSRT, and
there it also covers what formats, parses and looks up text: no `printf`
family, no `sscanf`, no stream of the C library, no `getenv`. The
few system calls that remain are listed with their reasons (rule 18).
(Checked by `make check-calls` and `make check-syms`, in optimised and
unoptimised objects, and by `make check-linked` on the linked module.)

**12. Multi-byte values are read and written a byte at a time**
(`rd_le32`, `wr_le16`, `rd_be16` ... of `dscacc.h`, `mem_move`), never
through a pointer of a wider type cast onto a byte buffer: a socket
address is byte-aligned, an unaligned access faults on some machines and
costs a split load on the others. No structure is laid over a buffer; a
buffer that an interface fills with a structure is declared as that
structure (the module's socket address is a union of the address types).
Memory the module lays out itself - a node of the tree of binding records -
is an array of words of one size, reached by index (`arr_u64`, `arr_ptr`),
in a block the zone aligns.

**13. Lengths are checked where they are used.** A read or a write at an
offset goes through a routine that checks it against the descriptor
(`rd_`/`wr_`, `ch_at`/`ch_put`, `dsc_put`, `dsc_part`, `dsc64_part`); sums
that could wrap are written as comparisons with what is left
(`n > max - len`, not `len + n > max`).

**14. Every status is checked** where the result decides what the program
does: a status of STR$ or of a zone by its low bit
(`$VMS_STATUS_SUCCESS`), a status of the system or of a lower function by
its value. A reason for a failure is a constant descriptor
that is pointed at or a class D string, never text copied into a buffer
the caller sized.

**15. Descriptor parameters are validated.** Every function that reads a
descriptor it is given checks it at its head, before anything else:
`DSC_IN(d)` / `DSC64_IN(d)`, and `DSC_IN_OPT` / `DSC64_IN_OPT` where NULL
is an allowed value (`dsc.h`, "checked descriptor parameters"). Valid is:
for a string, the data type text and class S - a pointer, or no pointer
and the length 0, and an end that does not wrap the address space - or
class D - empty, or a block of STR$'s zone that is intact and has exactly
the descriptor's length (VMSRT `src_of`: a longer length would let a read
run past the block, where its trailer check does not look); for 64-bit
data, the MBO and MBMO marks, class S, data type text, and the same rules
for pointer and length. A descriptor the function makes (OUT) is not
checked: it has nothing to be valid yet. Arrays of descriptors are checked
where an element is used.

NULL is an allowed value - and the check the `_OPT` form - only where the
function is in fact given one: it asks for NULL itself, or a caller hands
it NULL, or hands on a parameter of its own that may be NULL *at that
call*. A caller that has left on NULL before the call, has put something
in its place, or makes the call only in a branch that needs the parameter
hands on no NULL, and the callee's check is the strict one
(`standards/tools/fnheader.py`, `guarded`). And an optional parameter that
its function reads without asking is a NULL dereference waiting for its
caller: `fnheader.py --check` fails on it. The functions of `common/` are
the descriptor module's: a call of the program that hands NULL to one of
them where the module checks strictly fails the check.

A function whose checks are written by hand is listed under "no_check" in
`standards.json` with its reason; the module has none. An array
descriptor a function reads is checked the same way, with `ARR_IN`.

An invalid descriptor is a fault of the program, not of its input, and
the process is stopped at once with a report - continuing would act on
memory nobody can vouch for. The report names the file, line and
parameter, the descriptor's fields and the call stack (module + offset,
and the symbol where there is one). From a small program built on this
tree:

```
%DSC-F-BADDSC, invalid descriptor at demo.c:8: name
-DSC-I-FIELDS, expected a 32-bit descriptor: length 3, dtype 14, class 99, pointer 0x000055fc5a69f004
-DSC-I-FRAME, #0 demo+0x0000000000002682
-DSC-I-FRAME, #1 libc.so.6+0x000000000002a1ca
...
```

It goes to the standard error stream - for an nginx worker the error log -
unless a program has set an output of its own (`dsc_set_fatal_output`). The process then ends with a trap
(`SIGILL`, a core file where enabled).

A **segmentation fault** gets a report of the same kind - `SIGSEGV` or
`SIGBUS`, a write into a guard page as much as any other (`dsc.h`,
`dsc_fault_init`):

```
%DSC-F-ACCVIO, access violation (SIGSEGV): write to 0x00007fa330156000, instruction at demo+0x0000000000002709
-DSC-I-FRAME, #0 demo+0x0000000000002709
-DSC-I-FRAME, #1 libc.so.6+0x000000000002a1ca
...
```

The first line says what the instruction did (write to, read from,
execute at) to which address, and where the instruction is; the frames
are the faulting thread's, from that instruction on. It goes where the
report of a descriptor goes. Then the process ends as it would have
without the report: the signal's default action (a core file where
enabled) - nothing is handled and nothing goes on. The report is built
without STR$ and allocates nothing: the fault may have come while the
thread held a zone's lock. Should its output still wait for such a lock,
the process is ended after ten seconds all the same (`SIGALRM`). The
nginx module sets the report up in every worker that uses it.

The fault report's own functions are not checked - a check there would
report a fault while one is being reported - and VMSRT is not either: it
is a library with rules of its own, which checks every descriptor its
STR$, LIB$MOVC5_64 and array routines are given in its own way - and
treats a bad one the same: as a program error, which ends the process
with a report (`vmsrt/README.md`, "Program errors"). `dsc_fault_init`
gives VMSRT this program's report (`VRT$SET_FATAL_HANDLER`, `vrt_fatal` in
`dsc.c`), so VMSRT's first line ("%STR-F-ILLSTRCLA, illegal string class -
STR$COPY_DX: ...") comes out where the program's own reports do, followed
by the descriptor's fields and the stack dump, and the process stops as
on any other fault. `dsc_ok` asks VMSRT with `VRT$STR_CHECK`, which
answers with a status and ends nothing.

**16. Safe before fast.** Where a check costs time, the check stays.

**17. The normal course of a function has no jumps.** What a function
does when all goes well reads from top to bottom as branches and loops,
and it ends at its end: its result is in a variable, and the one `return`
that gives it back is its last statement. A loop ends by its condition - a
search has its "found" in it, a walk its status -, so there is no `break`
out of a loop and no `continue`: what does not apply to a turn of the loop
is the other branch of an `if`. A second try is a second call or a loop
that says how often (the five times a call starts over on a tree that was
replaced under it).

What leaves early is only the path that is not part of that course - a
failure (a parameter that cannot be used, no memory, an error of the
system, input that cannot be converted) or a refusal: by a
`return` with the failure, or by a `goto` that leads forward, to the place
where the function gives back what it holds. A jump does not skip code
that does not apply, does not end the function with its good result, and
does not go back. An answer is not a failure: "not found", "no" and
"nothing to do" are results, and they reach the end like any other.

(Checked by `standards/test/check_jumps.py`, as far as a program can. In
every source: no `goto` leads to a label above it, and no label is left
without one. In the sources that have been brought to the whole rule -
the list "strict" in `standards.json`, each with its number and why -
there is no `continue`, no `break` out of a loop, and the number of early
`return`s is the number a reviewer has looked at, each of them a failure;
a new one changes the number, and is looked at. Whether a jump leaves for
a failure is the reviewer's to check.)

How far the code is: the whole rule holds in the nginx module ("Where
this project stands" has the number). `python3 -I standards/test/check_jumps.py --config
standards.json --list <source>` names the early returns of a source.

**18. A call into the operating system is on the list.** Every name the
linked module takes from outside itself - all of them system interfaces,
or what the toolchain adds - stands on the list of the source that asks
for it, with the reason it is there: `nginx/calls.txt`,
`common/calls.txt`, `vmsrt/calls.txt`, and `vmsrt/toolchain.txt` for the
compiler and the linker. What a program can do itself it does not ask the
system for, and what the system hands back is checked where it is
received (rule 13). A new call needs a new line in its list, where a
review sees it; a source is held to its own list, so the module cannot
use a call only VMSRT has a reason for. (Checked by `make check-calls`
for the objects and by `make check-linked` for the linked module. nginx
is not on a list: it is the interface the module is written against.)

**19. A structure that holds descriptors is a control block.** A
descriptor is valid from the line that declares it (`$DESCRIPTOR_D`); a
structure that holds descriptors - or holds structures that do - is not:
C gives a local variable no value, and until the structure's `_init`
routine has run its descriptors are what the stack held. So such a
structure is a control block, as RMS's FAB and RAB are on OpenVMS
(`dsc.h`, "control blocks"):

- its first member is a `blk_head`: the block id (`FAB$B_BID`; one per
  type, numbered from `BLK$K_PROGRAM` by the source that defines the
  type) and the block length (`FAB$B_BLN`, the size of the structure),
  with a half that must be zero;
- whatever makes the block sets the head first (`blk_init`), after
  zeroing the block if it does;
- every function it is passed to checks the head at its head, with the
  descriptors: `BLK_IN(c, type)`, `BLK_IN_OPT` where NULL is allowed.
  `standards/tools/fnheader.py` writes the checks, as it writes `DSC_IN` -
  for every parameter that points to a control block, except in a function
  that makes the block it is given - and notes each check it adds in the
  function's change history;
- a local variable of such a type goes through what makes it before any
  other statement uses it (`standards/test/check_dsc.py`, its fifth rule);
- a block that is given back has its head zeroed, so that
  a pointer somebody kept finds no block at the next check;
- a structure that holds a descriptor or a control block by value and has
  no head fails `standards/test/check_dsc.py` (its sixth rule) - the type
  that should be a control block and is not. A pointer to a descriptor is
  not a descriptor held.

A head that is wrong is a program error, as an invalid descriptor is: the
block was never made, was overwritten, or is a block of another type. The
process stops with the same kind of report (rule 15):

```
%DSC-F-BADBLK, invalid control block at demo.c:9: c
-DSC-I-FIELDS, block id 0, mbz 0, block length 0 - expected block id 256, mbz 0, block length 12
-DSC-I-FRAME, #0 demo+0x00000000000026c5
...
```

OpenVMS answers such a block with `RMS$_FAB` to a program that can still
decide; here the error is in this program's own code, and there is nobody
to decide. The project has no control block: the nginx module has no
structure that holds a descriptor - its descriptors are
local variables, made (`dsc_view`, `arr_view`) before they are used
(`check_dsc.py` counts the types: 0). The rule and its checks stay for
the day a structure needs one. Why the length too: an id alone is two bytes that garbage matches once in 65536;
with the length and the zero half, eight bytes have to agree.

**20. A program error is never handled; only data errors are.** What
comes from outside - a client's address, a header a client sends, a word
of nginx's configuration - and is not what it should be is a data error:
a status, a refusal, a line in the log. A condition that only this
program's own code can bring about - a leaf of the tree arrived at
without room, a node that is neither leaf nor inner node, a binding
record found under another key than its own, a block asked for from a
zone that was not made, an invalid descriptor - is a program error: it is
not turned into a status nobody could act on, it ends the process with a
report and a stack dump (`PROGRAM_ERROR_IF` in `dsc.h`,
`%DSC-F-BUGCHECK`), so that the fault is found and fixed ("Program errors
and data errors" below). Such a check names the invariant and why it
holds where it stands.

**21. Memory is reached through its descriptor, never through an address
with an offset.** A buffer overflow is an address and an offset that
nobody held against the length - `p[i]`, `p + n`, `*p++`. So the product
has none of them: no subscript, no pointer arithmetic, no address handed
on with a count beside it. What it reads and writes it reaches through the
descriptor of the memory, with the accessors of `common/dscacc.h`:

- bytes and numbers of data: `rd_u8`, `rd_le32`, `rd_be16`, ... and
  `wr_u8`, `wr_le32`, ... - one byte at a time, so that no value is read
  from an address that may not be aligned for it (rule 12); `rd_eq`
  compares a part, `wr_set` stores one;
- characters of a 32-bit descriptor: `ch_at`, `ch_put`;
- a table is an array descriptor (`DSC$K_CLASS_A`: the element length and
  the size in bytes beside the address), made by `arr_view` (the caller's
  storage, `ARR_OF` for a fixed array); a number or a pointer in it is
  read with `arr_sz`, `arr_ptr`, ... and written with `arr_set_sz`,
  `arr_set_ptr`, ...; a table of elements that are used in place hands out
  the address of one element by `arr_ref`, which is used as that one
  object, by its fields.

Every accessor holds the offset or the index against the descriptor, and
one outside it is a program error (rule 20): the process stops with
`%DSC-F-BUGCHECK` and a stack dump:

```
%DSC-F-BUGCHECK, program error at common/dscacc.h:175: a read outside its descriptor
-DSC-I-FRAME, #0 demo+0x0000000000002760
...
```

Where the place comes from outside the code checks it first and the data
error is a status, as always. (The module has no such place: the nodes of
its tree are written by its own code alone, so a count or a link in one
that is not what it must be is a program error.)

An address is still passed where it names one object: a control block, a
record of nginx's. It goes into a view (`dsc64_view`, `arr_view`) and into
the system's calls (rule 6) - nowhere else is it combined
with a number.

The accessors' own subscripts stand between `#pragma clang unsafe_buffer_usage
begin` and `end` in `dscacc.h`, and nowhere else. (Checked by
`standards/test/check_buffers.py` in `make check`: it compiles the sources
with clang's `-Wunsafe-buffer-usage`, which reports every subscript and
every piece of pointer arithmetic, and fails on any in the sources brought
to the rule - the list "strict" in `standards.json` under "check_buffers" -
and on the pragma outside the accessors.)

How far the code is: the nginx module is brought to the rule in all five
of its builds (four as nginx can be configured, one with a small minimum
degree of the tree).
`common/dsc.c` and VMSRT are not held to it: the descriptor module and the
allocator are where an address and a length are put together in the first
place.

**Outside the rules, on purpose:** the tests are plain C harnesses - the
stand-in headers of nginx and the test programs use
the C library and index what they check by hand. Rules 4 to 21 are the
product's.

**Status of these rules.** All of them are what the code is, and the
checks named with them enforce them in `make check`.


## Program errors and data errors

The rule that decides every interface here: **a program error is never
handled - it ends the process with a report; only data errors are
handled.**

- A **program error** is a fault in the code that calls: an invalid
  descriptor (`%DSC-F-BADDSC`), a control block that was never made, was
  overwritten or has been closed (`%DSC-F-BADBLK`), a broken invariant
  (`%DSC-F-BUGCHECK`), a segmentation fault (`%DSC-F-ACCVIO`). Nothing
  the function could return would make the result right, and going on
  acts on memory nobody can vouch for. The report names the place and the
  call stack, and the process stops - with a dump where the system keeps
  one. nginx's master starts a new worker; the report and the dump show
  what to fix.
- A **data error** is input that is not what it should be. It is returned
  as a status, and the caller decides what it costs - never the process.

In the nginx module a word of a directive that cannot be used is refused
when the configuration is read, by name, and nginx does not start. At run
time the data errors are few: no memory for a request's state fails that
request, as nginx's own pool without memory does; no memory for a binding
record or for a node of the tree leaves that client connection unbound; a
backend that is no longer one of the upstream's servers, or is down,
hands the choice back to the balancer. What cannot happen if the module's
own code is right - a block asked for from a zone that was not made, a
node of the tree that is no node, a record under another key than its
own, a second record for one client connection and upstream block - ends
the worker with the report.
