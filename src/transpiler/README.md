# Harbour Transpiler

A whole-program source-to-source transpiler that turns Harbour `.prg`
code into strongly-typed C# `.cs`.

It is built **on top of** the Harbour 3.2 compiler front-end: it reuses
the lexer, preprocessor, parser, and symbol/type machinery, but
replaces the PCODE back-end with an AST-driven code emitter. The
codegen replacement is feature-flagged behind `-DHB_TRANSPILER`, so
the transpiler is built as a separate binary (`bin/hbtranspiler`)
without disturbing the stock Harbour compiler.

The transpiler's headline feature is **whole-program static analysis**
driven by a persistent per-function signature table
([`hbreftab.tab`](hbreftab.tab)). Cross-file information — by-ref
argument passing, parameter types inferred from call sites, return
types, `NIL` comparisons — all flow through this table to produce
strongly-typed C# output from dynamically-typed Harbour source.

---

## Quick start

```bash
# Build the transpiler — pick the one for your platform.
bash src/transpiler/build.sh      # macOS/Linux (clang)
src\transpiler\build.bat          # Windows (MSVC)

# Generate C# from a single .prg.
bin/hbtranspiler -Iinclude -osrc/transpiler/tests/csout/ src/transpiler/tests/test1.prg -GS
```

For multi-file projects, see [Whole-codebase workflow](#whole-codebase-workflow)
below — you need a one-time scan pass first.

---

## Output modes

The transpiler is invoked the same way as the Harbour compiler. The
`-G*` family of flags chooses what to emit:

| Flag  | Output                  | Description                                          |
|-------|--------------------------|------------------------------------------------------|
| `-GS` | `<file>.cs`              | Strongly-typed C# source                             |
| `-GF` | *(none — updates table)* | Function-table scan only; required before `-GS` on multi-file projects |

Additional CLI flags:

| Flag                    | Purpose                                                           |
|-------------------------|-------------------------------------------------------------------|
| `-o<dir>/`              | Redirect `.cs` output to `<dir>/` instead of alongside the source |
| `--reftab=<path>`       | Override the default `hbreftab.tab` location                      |
| `--defines-map=<path>`  | Qualify identifier references to per-source `<Name>Const` classes and type `#define` references (see [Defines map](#defines-map)) |
| `--fieldtypes=<path>`   | ORM def-class field-type map (`fieldtypes.tsv`) — `ConstructORMTable(XxxDef())` receivers type as the model `XxxTable` and their field accesses resolve to exact C# types (see [ORM def-class typing](#orm-def-class-typing)) |
| `--var-types=<path>`    | `NAME<TAB>TYPE` hints for non-Hungarian names (`i`, `j`, `k` …): accepted by the W0021 gate and fed to inference ([`hbvartypes.c`](hbvartypes.c)) |
| `--preload-list=<path>` | Extra `.ch` headers whose rules are loaded at startup on top of `std.ch` + `common.ch` (see test47) |
| `--filename-casing=<path>` | `<stem><TAB><CamelCase>` map overriding on-disk file-stem casing for derived identifiers — file-static prefixes, file-mangled STATIC FUNCTION names, `<Name>Const` classes ([`hbfilecase.c`](hbfilecase.c)) |
| `--hbx=<path>`          | Merge an `.hbx` file's `DYNAMIC` entries into the canonical function-name map so `hb_bitand` / `hb_bitAnd` / `hb_BitAnd` all emit one spelling ([`hbhbxcanon.c`](hbhbxcanon.c)); repeatable. Adds to what the startup auto-load found — `/opt/harbour/{include/harbour,contrib}`, then `<bin>/../include` and `<bin>/../contrib` relative to the transpiler binary, then cwd-relative `include/` and `contrib/`. Every name also records its owner — core (`include/*.hbx`) or the contrib library whose directory holds its `.hbx` — and the C# emitter routes core names to `HbRuntime` and a library's names to that library's class; core wins a name both list, and an explicit `--hbx` file counts as core (see [Contrib libraries](#contrib-libraries)). The binary-relative walk is what makes an absolute `HBTRANSPILER` path work from another repo's root; it once tested for `/` only, so on Windows the canon set loaded empty and every RTL name emitted bare and lower-cased (`hb_bitand`, invisible to the stub generator) — 2140 build errors that read as unrelated |
| `--type-audit=<path>`   | Append a TSV row for every place inference fell back (USUAL return, weak hash, OBJECT param, blocked int candidate, ORM narrowing …) — the type-debt leaderboard; never gates. The file is opened in append mode across a whole pipeline run and the 41-line header is written only when the file is empty (an explicit seek — `ftell()` on a fresh append stream is 0 under MSVC, which once re-emitted the header per invocation) |

The driver pipeline in the sibling `easipos-transpiled` repo passes all
of these on every invocation (`scripts/transpile_common.py` is the one
canonical command line).

---

## Architecture

```
                      .prg source
                          │
                          ▼
              ┌──────────────────────┐
              │  preprocessor (pp)   │
              └──────────┬───────────┘
                         ▼
              ┌──────────────────────┐
              │  lexer (harbour.y)   │
              └──────────┬───────────┘
                         ▼
              ┌──────────────────────┐
              │   parser (yacc)      │  ← modified to emit AST
              └──────────┬───────────┘     when HB_TRANSPILER is set
                         ▼
                ┌──────────────────┐
                │      AST         │   hbast.c
                └────────┬─────────┘
                         │
              ┌──────────┴──────────┐
              ▼                     ▼
        hb_compGenScan        hb_compGenCSharp
        (genscan.c)           (gencsharp.c)
              │                     │
              ▼                     ▼
        hbreftab.tab              .cs
```

The AST is built once during parsing and is then walked by whichever
back-end the `-G*` flag selected. Both back-ends share the same helper
machinery in [`hbast.c`](hbast.c) and the type-inference engine in
[`hbtypes.c`](hbtypes.c).

The `-GS` back-end **loads** `hbreftab.tab` at startup and consults it
for every function declaration and call site. The `-GF`
scanner **writes** the table by walking the AST and running the same
inference engine that `-GS` uses.

---

## Source layout

| File                              | Purpose                                                                 |
|-----------------------------------|-------------------------------------------------------------------------|
| **Build / driver**                |                                                                          |
| [`build.sh`](build.sh)            | Single-shot clang command — produces `bin/hbtranspiler`                 |
| [`build.bat`](build.bat)          | MSVC counterpart: `vcvarsall` + `cl` + `link` against the `hbcommon`/`hbnortl` libs `call-win-make.bat` builds. `HB_ARCH` / `HB_LIBDIR` / `HB_OUT` select the target (x86 default; `arm64` against `lib/win/msvcarm64` for a native binary, ~2× faster than x86 emulation on an ARM64 host, byte-identical output) |
| [`hbmain.c`](hbmain.c)            | Top-level driver: dispatches to the chosen `-G*` back-end               |
| [`cmdcheck.c`](cmdcheck.c)        | Command-line option parser (`-G*` flag handling lives here)             |
| **Front-end (largely unchanged)** |                                                                          |
| [`harbour.y`](harbour.y), [`harbour.yyc`](harbour.yyc) | Yacc grammar with AST-emitting actions guarded by `HB_TRANSPILER` |
| [`ppcomp.c`](ppcomp.c)            | Preprocessor glue                                                       |
| [`complex.c`](complex.c), [`expropta.c`](expropta.c) | Lexer / expression helpers                       |
| [`pcodestubs.c`](pcodestubs.c)    | No-op stubs for the PCODE back-end (the transpiler skips PCODE entirely)|
| [`genstubs.c`](genstubs.c)        | Stubs for the C/HRB back-ends (also unused in the transpiler)           |
| **AST + analysis**                |                                                                          |
| [`hbast.c`](hbast.c)              | AST node types, builder API (`hb_astAddX`, `hb_astBeginY`, …)           |
| [`hbtypes.c`](hbtypes.c)          | Five-pass type inference engine (see Type system below)                 |
| [`hbclsparse.c`](hbclsparse.c)    | CLASS / METHOD pre-parser                                               |
| **Function tables**               |                                                                          |
| [`hbfunctab.c`](hbfunctab.c) + [`hbfuncs.tab`](hbfuncs.tab) | Standard-library function knowledge — return types and `HbRuntime` prefix mapping. Generated by [`tools/genfunctab.py`](tools/genfunctab.py). `--funcs=<path>` reads more rows of the same format after it: the return types of a program's own native functions (EasiPOS's native/*.cs). |
| [`hbreftab.c`](hbreftab.c) + `hbreftab.tab` | User-defined function signature table + class member registry + INHERIT edges. Generated by `-GF`. |
| [`hbvartypes.c`](hbvartypes.c) | `--var-types` hint table (non-Hungarian names → types)             |
| **Project maps**                  |                                                                          |
| [`hbdefinemap.c`](hbdefinemap.c) | `--defines-map` loader: `#define` → `<Name>Const` class + C# type   |
| [`hbfieldtypes.c`](hbfieldtypes.c) | `--fieldtypes` loader: ORM def-class field contracts + family bases |
| [`hbfilecase.c`](hbfilecase.c)   | `--filename-casing` loader: file-stem CamelCase map                |
| [`hbhbxcanon.c`](hbhbxcanon.c)   | `--hbx` loader: canonical function-name casing, and each name's owning contrib library, from `.hbx` files |
| **Back-ends**                     |                                                                          |
| [`gencsharp.c`](gencsharp.c)      | `-GS` C# emitter                                                         |
| [`genscan.c`](genscan.c)          | `-GF` scan-only entry point                                             |
| **Runtime + tooling**             |                                                                          |
| [`HbRuntime/`](HbRuntime/)        | C# implementations of core Harbour builtins (`QOut`, `Str`, `Len`, …): one `partial class HbRuntime`, split by category — `HbRuntime.cs` the core the emitter leans on, `HbRuntime.<Category>.cs` the rest (Numbers, Strings, Transform, Dates, Arrays, Hashes, Files, FileSystem, Process, Console, Set, Constants, Threads, Sockets, Serial, Codecs, Errors, Objects). A project of its own, `HbRuntime.csproj`, which an application references (it is built once and skipped while unchanged); being another assembly, it is not extended by a partial class in the application, and it finds the application's `Program` among the loaded assemblies. The suite builds its own copy with the libraries' sources, and copies a new `HbRuntime.dll` beside each test rather than rebuilding it while the public surface (the reference assembly) is unchanged |
| [`libraries/<lib>/`](libraries/)  | One C# project per contrib library (`HbWin`, `HbSqlit3`, `Xhb`, …): implementations plus generated stubs — see [Contrib libraries](#contrib-libraries) |
| [`tools/genfunctab.py`](tools/genfunctab.py) | Generates `hbfuncs.tab` from `HbRuntime/` + Harbour doc blocks |
| [`tools/gendefines.py`](tools/gendefines.py) | Harvests literal `#define`s into per-source `<Name>Const.cs` classes + `defines_map.txt` |
| [`tools/test_gendefines.py`](tools/test_gendefines.py) | gendefines.py's tests of its `#define` value reading; runsuite.py's gen stage runs them first and stops on a failure |
| [`tools/filter_w0022.py`](tools/filter_w0022.py) | Drops the W0022s a converged reftab shows were transient (no `C` flag on the slot) from a scan's warning log |
| [`tools/verify-atref.py`](tools/verify-atref.py) | Checks `/*@*/` out-parameter annotations against the reftab's `W` / `R` flags (`--src`, `--reftab`, `--out`, `--tsv` for a type audit) |
| [`tools/netsurface/`](tools/netsurface/) | Writes the `--extern=` table from .NET assemblies' metadata: the classes a program reaches through COM, their methods' parameters (`out`, `ref`) and types (`dotnet run --project tools/netsurface -- <out.tab> <dll>...`) |
| [`tools/exceptionlog/`](tools/exceptionlog/) | A .NET startup hook for a transpiled program (`DOTNET_STARTUP_HOOKS=<…>\ExceptionLog.dll`, the log in `EXCEPTIONLOG`): every distinct exception logged once with its thread's whole stack as it is thrown, caught or not, and a summary by count at exit. It finds what the program's own traceback cannot: an error in a thread, whose frames below `hb_threadStart()`'s reflection call are lost to it, and the exceptions HbRuntime throws and catches itself |
| **Tests**                         |                                                                          |
| [`tests/`](tests/)                | Numbered `.prg` test cases, their reference outputs (`csout/`, `defines/`), the negative tests (`errors/`, `errors/run.py`) and the runner, `runtests.bat` → `runsuite.py` — see [Tests](#tests) |
| **Vendored Harbour sources**      |                                                                          |
| [`include/`](include/), [`src/`](src/) | Copies of the handful of stock-Harbour files the transpiler must tweak, so the Harbour tree itself stays pristine — see [Vendored Harbour sources](#vendored-harbour-sources) |

---

## Vendored Harbour sources

The transpiler reuses Harbour's preprocessor, lexer and AST plumbing,
which meant a few small changes to files that ship with stock Harbour.
So that the **stock Harbour tree stays byte-for-byte pristine** — which
matters when this transpiler is dropped on top of an unmodified Harbour
checkout — those changed files are kept as *copies* under
`src/transpiler/`, and `build.sh` compiles/includes the copies instead
of the originals. Nothing under Harbour's own `include/`, `src/pp/`,
`src/common/` or `src/compiler/` is modified.

| Vendored copy | Mirrors | How the build uses it |
|---------------|---------|------------------------|
| `src/transpiler/src/pp/ppcore.c`        | `src/pp/ppcore.c`        | compiled directly (build.sh) — carries `#pragma BEGINCSHARP` / `ENDCSHARP` and its callback setter (see [Embedding C#](#embedding-c--pragma-begincsharp)), and the callback `#ifdef` asks about names the transpiler keeps out of the preprocessor (see [Preprocessor conditionals](#preprocessor-conditionals)) |
| `src/transpiler/src/common/expropt2.c`  | `src/common/expropt2.c`  | compiled directly (build.sh) |
| `src/transpiler/src/compiler/hbusage.c` | `src/compiler/hbusage.c` | compiled directly (build.sh) |
| `src/transpiler/include/hbcompdf.h`     | `include/hbcompdf.h`     | `#include`d — adds the `ast` member + `HB_LANG_*` |
| `src/transpiler/include/hbpp.h`         | `include/hbpp.h`         | `#include`d — adds `HB_PP_TOKEN_COMMENT` |
| `src/transpiler/include/hbexpra.c`      | `include/hbexpra.c`      | `#include`d by `expropta.c` |
| `src/transpiler/include/hbexprb.c`      | `include/hbexprb.c`      | `#include`d by `exproptb.c` |
| `src/transpiler/include/hbcomp.h`       | `include/hbcomp.h`       | **pristine** redirector (see below) |
| `src/transpiler/include/hbapi.h`        | `include/hbapi.h`        | **pristine** redirector (see below) |
| `src/transpiler/include/hbmacro.h`      | `include/hbmacro.h`      | **pristine** redirector (see below) |

`build.sh` puts `-Isrc/transpiler/include` **ahead of** `-I./include`, so
a `#include "hbcompdf.h"` from a transpiler unit resolves to the vendored
copy. The catch: a quote-include is resolved relative to the *including*
file's own directory first. Stock `include/hbcomp.h` does
`#include "hbapi.h"` → `#include "hbcompdf.h"`, all found inside
`include/` (the pristine versions) before the `-I` path is consulted, and
the include guard then blocks our copies. The three **pristine
redirector** headers (`hbcomp.h`, `hbapi.h`, `hbmacro.h`) are verbatim
copies whose sole job is to keep that chain inside
`src/transpiler/include/` so it lands on the vendored `hbcompdf.h` /
`hbpp.h`. They carry no edits of their own — just re-copy them from
`include/` in the unlikely event stock Harbour ever changes them.

Two files that were originally changed are **not** vendored, because the
transpiler never compiles them — they were reverted to pristine too:
`src/pp/hbpp.c` (only a `-k` "keep comments" flag on the *standalone*
`hbpp` tool; the transpiler calls `hb_pp_setComments()` from `ppcore.c`
directly) and `src/rtl/hbcom.c` (an unrelated `hb_comGetPortNum()`
bugfix).

---

## The two function tables

These are the heart of how the transpiler generates *strongly-typed*
C# from a dynamically-typed source language. They live in flat text
files so they're cheap to read, easy to inspect, and trivially
overridable.

### `hbfuncs.tab` — standard library

Records two pieces of information about each known Harbour standard
library function:

```
NAME<TAB>RETTYPE<TAB>PREFIX
STR     STRING       HbRuntime
LEN     NUMERIC      HbRuntime
ABS     NUMERIC      HbRuntime
…
```

- **RETTYPE** — declared return type, used by the type-propagation
  pass in [`hbtypes.c`](hbtypes.c) so callers of e.g. `Str()` know
  the result is a `STRING`. One of `STRING`, `NUMERIC`, `INTEGER`,
  `LOGICAL`, `DATE`, `TIMESTAMP`, `ARRAY`, `HASH`, `OBJECT`, `BLOCK`, or
  `-` if unknown. `INTEGER` is a C# integral return (`long`): the
  `hb_bit*` family, so a bit setter `RETURN IIF( lx, hb_bitOr(…),
  hb_bitAnd(…) )` returns `long` into an `AS INTEGER` member uncast, and a
  division of one still gets the `(decimal)` that keeps `/` Harbour's
  (test121). A `-` says nothing, so a local such a call initialises takes
  its type from its Hungarian prefix: `hCopy := hb_HClone( h )` is a
  hash, `nSev := hb_HGetDef( h, "sev", 0 )` a number (test116). It used
  to mean "dynamic on purpose" and beat the prefix, which turned those
  locals `dynamic`. `AClone()` and `hb_HClone()` give back what they were
  given: a FIXED array, a typed list, a record or a typed hash keeps its
  type ahead of the table's `ARRAY` or `-` (hb_astInferExprType), as
  HbRuntime's `AClone<T>( T[] )` and `hb_HClone<K, V>` keep the C# type.
- **PREFIX** — namespace to remap to when emitting C#. A row with
  `HbRuntime` is HbRuntime's function, called by its bare name,
  `NAME(...)`, since the program's project imports HbRuntime statically
  (the emitted C# has no using lines: EasiPOS's host/GlobalUsings.cs,
  the suite's namespace wrapper and the RTL harness's project supply
  them).
  The call keeps `HbRuntime.NAME(...)` where C# would bind the bare name
  to something nearer: a parameter, local or codeblock parameter of that
  name, a member of the class being emitted or of an ancestor (Queue's
  and Stack's `Len`, SQLtTable's `Eval`), or a program function of the
  name, which Program's static import brings in beside HbRuntime's
  (`hb_csRuntime` in gencsharp.c). The emitter's own helpers (`StrCmp`,
  `FuncPtr`, `GETMEMBER` …) follow the same rule. `-` means "leave the
  name alone".

A row's PREFIX comes from HbRuntime: `genfunctab.py` gives `HbRuntime`
to every public static method of `class HbRuntime` (only that class — the
file's other classes are not reached as `HbRuntime.<name>`), whatever the
case of its first letter and generic or not: `hb_socketRecv`, `__Quit`,
`hb_default<T>`. Until 2026-09-22 it took only names starting in upper
case, so no `hb_*` function had a row or a return type. So declaring a
method routes every call of that name to it, and a function the program
defines is exempt: as Harbour's linker has it, the program's own function
is called, not HbRuntime's (test109). HbRuntime.cs once carried
placeholders for EasiPOS's own functions, and all 9,060 calls to its
`GetFlag` returned NIL. Keep HbRuntime to Harbour's core library and the
emitter's helpers.

The file is **generated** by [`tools/genfunctab.py`](tools/genfunctab.py)
which combines two sources of truth:

1. Every `public static` method in [`HbRuntime/`](HbRuntime/) — these
   become rows with `PREFIX=HbRuntime`.
2. Every `$SYNTAX$` block under [`doc/en/`](../../doc/en/) and
   [`contrib/.../doc/`](../../contrib/) — the token after the `-->`
   arrow is mapped through Hungarian-prefix conventions to a return
   type (`cFoo` → STRING, `nFoo` → NUMERIC, …).

Re-run after editing HbRuntime or after pulling new doc blocks:

```bash
python3 src/transpiler/tools/genfunctab.py
```

The transpiler loads it at startup from the checkout it was built in —
`<bin>/../src/transpiler/hbfuncs.tab`, the binary's directory taken from
`argv[0]` — and failing that from `src/transpiler/hbfuncs.tab` under the
current directory. If neither opens it names both paths and exits 1: an
empty table would route no core call to HbRuntime.

### `hbreftab.tab` — user-defined functions

Records the **whole-program signature** of every `FUNCTION` and
`PROCEDURE` in the codebase being transpiled. This is where all the
cross-file static analysis results live.

```
NAME<TAB>FLAGS<TAB>RETTYPE<TAB>NPARAMS<TAB>PARAM_1<TAB>...<TAB>PARAM_N

  FLAGS    = a string of flag letters, or "-" for none:
               V = variadic (uses PCount/HB_PValue/HB_Parameter/HB_AParams)
               S = some call site forwards `...` to it
               K = a class marker, D = a dynamic class (`::&( name )`),
                   R = a record (with K): the parameters are its fields, in order
               P = a PUBLIC variable (RETTYPE holds its owning .prg),
                   A = a PUBLIC declared with a size
               N = a PROCEDURE, or a method declared as one: no value,
                   C# void (a block ending in a call to it yields NIL)
  RETTYPE  = inferred return type (NUMERIC/STRING/...) or "-" if unknown
  PARAM    = name:type:pflags
  pflags   = a string of flag letters, or "-" for none:
               R = by-ref (some call site uses @var)
               N = nilable (body compares/assigns to NIL)
               C = conflict (two call sites disagreed on the type)
               W = reassigned as a whole in the body (`p := expr`)
               D = declared default — a top-level `DEFAULT p TO v` /
                   `hb_default(@p, v)` in the body (see NIL semantics)
               T = declared type — `p AS CLASS X` / `p AS ARRAY OF …`:
                   the slot's type is the declaration's, and no caller
                   refines it (see the ladder's declaration rung)
               O = some caller leaves the slot empty (past its last
                   argument, a gap, NIL), gathered over every caller
                   (W0043)
               L = the declared default is a C# constant, a number, a
                   logical or a #define (W0044)
               Z = the declared default is 0 or .F., which an omitted
                   value is in C# anyway (W0043 is silent)
             Letters can combine in any order, e.g. "RN" or "NR".
  The --extern= table adds row flag X (a .NET class, RETTYPE its C#
  name) and pflag U (an out parameter); see "External .NET classes".
```

Example after a scan:

```
swap         -  -        2  nX:NUMERIC:R    nY:NUMERIC:R
fred         -  -        3  nA:NUMERIC:-    nB:NUMERIC:N   nC:NUMERIC:N
doubleit     -  NUMERIC  1  n:NUMERIC:-
quadrupleit  -  NUMERIC  1  n:NUMERIC:-
```

Six pieces of cross-file information feed the emitters:

1. **By-ref slots** (`R`) — marked when *any* call site uses `@var`.
   The declaration emits `ref decimal nX`; every call site emits
   `Swap(ref a, ref b)`. See [test19a.prg](tests/test19a.prg).

   Harbour decides by-ref *per call site* — `Foo(@x)` is by-ref,
   `Foo(x)` is by-value — but C# decides it in the *signature*: once
   the parameter emits `ref`, every call must pass `ref` (CS1620).
   So `hb_csEmitCallArgs` emits `ref` even for a *bare* variable
   argument to a by-ref parameter (`Foo(x)` → `Foo(ref x)`); the
   variable is an lvalue, so it binds. **Caveat:** this grants the
   callee write-back the bare Harbour call did not have. For a
   parameter reached by `@` elsewhere that is the design intent and
   usually harmless (e.g. `SockClose(oSocket)` nilling a closed
   socket), but it is a genuine semantic shift for any bare caller
   that relied on by-value. See [test64.prg](tests/test64.prg).

   The scan resolves the receiver of a method send before it looks the
   callee up: `oCdS:Query(@aHistory)` keys on the receiver's recorded
   class (`EasiCdS::EasiCdS__Query`), not on `Self:` / `::` sends only.
   That is what lets by-ref *reassignment* propagate through a
   forwarder — a parameter merely passed on with `@` into a method that
   reassigns it keeps its own `ref` instead of decaying to a W0023
   "redundant `@`" and a local copy the caller never sees. See
   [test86.prg](tests/test86.prg).
2. **Declared parameter count** — lets the emitter add `= default` (or
   `= null` for nilable) to trailing params so `Fred(x)` calling
   `PROCEDURE Fred(a, b, c)` works.
3. **Parameter names** — lets the emitter switch to **C# named-argument
   syntax** when a call site has a middle gap, e.g. `Fred(x, , z)` →
   `Fred(x, nC: z)`.
4. **Nilable slots** (`N`) — detected when the function body contains
   `param == NIL`, `param != NIL`, or `param := NIL`. The slot is
   emitted as `T?` in C# so the Harbour NIL semantics is preserved.
   See [test18.prg](tests/test18.prg).
5. **Return types** — inferred from the function body and from calls
   to other functions whose return types are already known. Lets
   cross-file call chains stay strongly typed.
   See [test20a.prg](tests/test20a.prg) / [test20b.prg](tests/test20b.prg).
6. **Call-site parameter-type refinement** — when `Main` calls
   `QuadrupleIt(5)`, `QuadrupleIt`'s parameter `n` is refined from
   `USUAL` to `NUMERIC` in the table, and subsequent emitters render
   it as `decimal`. Conflicts between call sites (e.g. `Foo(42)` then
   `Foo("hello")`) produce a warning and freeze the slot as `USUAL`
   with the `C` flag set to prevent subsequent refinement attempts.

**Class rows.** The same table carries per-class information keyed
`Class::…`:

```
ATrust::ATrust__GenerateInitKey  -  NUMERIC  2  oTransaction:OBJECT:-  oPOSStatus:OBJECT:-
BrowseDialog::nBrowseType        -  INTEGER  0
POSStatus::oClerk                -  Clerk    0
```

- `Class::Class__Method` rows are method signatures (same columns as
  functions).
- `Class::member` rows are the **member registry** — every `VAR x AS
  <type>` declared in a CLASS, registered in scan Pass 0. SEND
  inference and the emitter consult them for class-typed receivers,
  walking the INHERIT chain (recorded as `I=<Parent>` tail rows), so a
  member typed `AS INTEGER` in `sharedx/transaction.prg` is `long` at
  every `oTransaction:nSaleClkNo` site in every other file. A generic
  `VAR oClerk AS OBJECT` is *name-seeded* to class `Clerk` only when
  the stem is a registered class or a generated ORM model
  (`oClerkTable` → `ClerkTable`); unconditional seeding once exploded
  the build via `oPLU` → nonexistent `PLU`. An `o<Class>` parameter no
  caller refines is seeded the same way (test133).

By default it is `src/transpiler/hbreftab.tab` of the checkout whose
`bin/` holds the binary (from `argv[0]`; under the current directory
when `argv[0]` names none), which is where the test suite keeps it;
`--reftab=<path>` puts it anywhere else, as the EasiPOS pipeline does.

#### Whole-codebase workflow

For a multi-file project, none of the cross-file information above
can be discovered by parsing each file in isolation — `module_a.prg`
might define `Swap` while the `@a` argument proving its first
parameter is by-ref lives in `module_b.prg`. The solution is a
one-time scan pass:

```bash
# 1. Build / refresh the table from the WHOLE codebase. -GF parses
#    each file but writes nothing except hbreftab.tab. Re-run any
#    time signatures or call-site usage changes.
for f in src/**/*.prg; do
   bin/hbtranspiler -GF -Iinclude "$f"
done

# 2. Now generate code. The C# emitter automatically loads
#    hbreftab.tab at startup; transpiles can run in parallel.
for f in src/**/*.prg; do
   bin/hbtranspiler -GS -Iinclude "$f"
done
```

**Convergence.** One `-GF` pass propagates a class-typed parameter
one hop along the call chain (`ecr.prg` → `ECRLoop` → `ECRTran`), so
a real codebase needs the whole loop repeated until the table stops
changing. The driver pipeline (`easipos-transpiled/scripts/scan.py`)
does exactly that — re-runs the loop until the reftab's md5 is stable,
typically 5 passes on EasiPOS (~3.5 min for 677 files). File-order
independence within a pass is guaranteed by the three-pass structure
of [`hb_refTabCollect`](hbreftab.c) (see [Scan pipeline](#scan-pipeline)).
A slot that reaches a genuine cross-site conflict is frozen (`C` flag)
so the loop cannot oscillate; the type environment likewise freezes a
USUAL↔class oscillation once polymorphic ORM locals became common.
OBJECT is one-way too: it is the generic `o`-prefix fallback and
strictly weaker than a concrete class, so `OBJECT → Transaction` is a
refinement and the reverse is refused. Pass 2 of `hb_astPropagate`
loops to a fixed point with no iteration cap, and two call sites
disagreeing about an `oTransaction` slot once ping-ponged it
`Transaction ↔ OBJECT` forever — a latent 100 %-CPU hang in the scan
gate, reproducible with `fsplitpl.prg` against an un-refined reftab.
`hb_typeEnvSet` also reports "changed" only when the stored type
actually differs, as defence in depth.

Working multi-file demos:

- [`test19a.prg`](tests/test19a.prg) + [`test19b.prg`](tests/test19b.prg)
  — cross-file by-ref detection (the `Swap` pair).
- [`test20a.prg`](tests/test20a.prg) + [`test20b.prg`](tests/test20b.prg)
  — cross-file return-type propagation + call-site parameter-type
  refinement (the `DoubleIt` / `QuadrupleIt` pair).

The test build scripts special-case both pairs to build a single
`test19` / `test20` executable from each.

#### Two builds, one signature: `--reconcile`

A program built twice from mostly the same sources, with different
defines and different files around them (EasiPOS's product and its test
program), is scanned into two tables, and each types a routine from its
own build's callers alone: a by-ref slot only where one of THAT build's
callers passes `@`, a short overload only where one of them leaves the
by-ref tail out, a slot's class as far as they agree. Once the two
builds' C# are one tree, a routine has one signature, and it has to
serve both builds' callers. A run that compiles nothing merges them:

```bash
hbtranspiler -I<include> --reftab=<this build's> \
             --reconcile=<other build's> --reconcile-out=<path>
```

For every routine both tables define, `<path>` gets this build's row
with what the other build's callers recorded added: row flags `V` and
`S`, the call arities (`A=`), and per slot `R`, `O`, `N`, `W`, `C` and
the type, merged as one caller's argument type merges into a slot (HASH
with HASHC is HASHC, INTEGER with NUMERIC is NUMERIC, two classes their
common ancestor). Two types that do not merge are W0045, the slot USUAL
(C# dynamic), and the run exits 1. Each build keeps its own return type
and `D`/`L`/`Z`/`T`, and a routine whose parameter counts differ between
the builds is left alone and counted. Run it once per build, each with
the other; the merge commutes, so both come out alike. The emitter then
reads `<path>` (`--reftab=<path> ... -GS`), while the scan keeps its own
table, whose types each pass re-derives from its own callers. EasiPOS's
gen_cs.py does exactly this (tests/errors/reconcile_*.prg).

#### External .NET classes: `--extern`

A Harbour program reaches a COM object through `win_oleCreateObject()`
and late binding. Where that object is a .NET class (EasiPOS's EasiPos.*
connectors), the C# needs no COM: it references the class's .NET build and
calls it directly. Through `dynamic` that fails as soon as a call passes
`@`: C# has two by-reference mechanisms, `ref` and `out`, the binder will
not take a `ref` argument for an `out` parameter, and only the method
says which one it has. So the transpiler is told about the class:

```bash
hbtranspiler ... --extern=<table> ...      # with -GF and with -GS
```

`<table>` is in this table's row format, with two letters more: row flag
`X` marks a .NET class, its RETTYPE the C# type name, pflag `U` an
`out` parameter (by reference, as `R` is), and pflags `I` and `J` a
whole-number parameter that is an `int` or a `uint` in .NET. `tools/netsurface` writes it
from the assemblies' metadata (every public class marked
`[ComVisible(true)]`, its public instance methods; a type with no tag
below, a property or an overload stops it, exit 1). It names a class's
row `<Class>Proxy`, for the variable that holds the object (a program's
own wrapper class often has the class's name), gives it the interface
`I<Class>` as its C# type where the class has one, and leaves out a
class that implements another's interface (a mock):

```
EasiSIProxy                           X  EasiPos.EasiSI.IEasiSI  0
EasiSIProxy::EasiSIProxy__Version     -  STRING                  0
EasiSIProxy::EasiSIProxy__SystemInfo  N  -                       11  pcName:STRING:TU ...
```

The types are the tags that map back to the C# type exactly: string
STRING, long INTEGER, decimal NUMERIC, bool LOGICAL, DateTime TIMESTAMP,
DateOnly DATE, object USUAL. An `int` or a `uint` is INTEGER too, the
program's whole number, with its pflag on a parameter (a return needs
none: C# widens it). Every slot is `T`, so no caller refines it.
The scan and the emitter load the table after the reftab, and its rows
are never saved. With it:

- the class is known, so the name rule types a variable that names it
  (`soEasiSIProxy` is an `EasiSIProxy`), and a declaration can name it;
- the class prints as its C# name (`public static EasiPos.EasiSI.IEasiSI
  EasiSI_soEasiSIProxy;`), and its calls bind and are checked when C# builds:
  a method's return type types the result, as a Harbour class's does;
- `@x` into an `out` parameter is `out x`; a local of another type goes
  through the reference shim's temporary, as for any by-ref slot
  (`long _hbref_nSize`, copied back after the call); an omitted `out`
  is `out _`;
- a value into an `int` or `uint` parameter is narrowed at the call,
  `checked((int)(iPort))`, so a number that does not fit throws where a
  plain cast would wrap; `@x` into one goes through a temporary of the
  .NET type (`int _hbref_iNo;` for an `out`, seeded
  `checked((int)(iNo))` for a `ref`) and is copied back. The library's
  interface stays as it is, whatever widths it chose.

What creates the object is the program's: EasiPOS's ConnectorCreate()
creates it in a BEGINCSHARP block (`new EasiPos.EasiSI.EasiSI()`), its
Harbour side keeping `win_oleCreateObject()`. tests/errors/extern_shim.prg.

The runtime's own classes are declared the same way, in
`hbclasses.tab` beside hbfuncs.tab, loaded with the `--extern=` table
and never saved: Harbour's `Error` is HbRuntime's `HbError`, with its
members typed (`subSystem` STRING, `subCode` NUMERIC, `description`,
`operation`, `canRetry` LOGICAL, …). So `oError` is an `HbError` by its
name wherever it appears (`ErrorNew()`, `RECOVER USING`, the WITH
block's parameter, a codeblock's, an error routine's) and its member
reads are typed (test152). The name is the way: Harbour's own `-w3`
refuses `AS CLASS Error`, no such class being declared to its compiler
(W0025). Until 2026-10-15 the scan knew no such class and every
`oError` was `dynamic`.

**Directory()'s entries** are a record there, `DirectoryEntry( cName,
nSize, dDate, cTime, cAttr )` (row flags `KR`, the fields its
parameters), which HbRuntime declares as a class of that name;
hbfuncs.tab gives Directory() and hb_DirScan() `ARRAY<DirectoryEntry>`
(genfunctab.py; a list's class name keeps its spelling in the table).
So `aDir[ i ][ F_NAME ]` is the entry's `cName`, a string, wherever the
list goes: an `a` local, a FOR EACH, a codeblock's parameter. The
positions are directry.ch's `F_NAME` to `F_ATTR`, which the
constant-subscript test knows by name, Harbour's own header being in no
defines map. test178.

**Function pointers.** An `f` parameter or local holds a function
taken with `@Name()` and called with `:exec()`; untyped, it is a
`dynamic` called through `Eval()`. `AS FUNCTION Model` declares that it
has Model's signature (FUNC<Model> to the scan), and it is then a C#
delegate, `Func<P1, …, R>` of Model's parameter and return types as
their declarations have them, `Action<…>` for a procedure
(hb_csDelegateType()). `@Other()` given to it, as an argument or in an
assignment, is a lambda of Model's parameters that calls Other
(hb_csEmitFunRefAs()), so the C# compiler says whether Other takes
them; `f:exec( … )` is a direct call with its arguments emitted as a
call to Model takes them, and a parameter the call leaves out is passed
`default`, a delegate having no optional ones; the scan types the call
with Model's return. A Model with a by-reference parameter cannot be a
`Func<>`, and the pointer stays as it was. astype.ch removes the
declaration for Harbour. test180.

**Handles** are five more of the runtime's classes there: a socket
(`HbSocket`), a thread (`HbThread`), a mutex (`HbMutex`), and hbsqlit3's
connection and statement (`HbSqlit3.Sqlite3Db`, `HbSqlit3.Sqlite3Stmt`). A `p` name
that ends in the kind is one, and that is a declaration, as an array
name is: `pSocket` and `pListenSocket`, `pDBConnection` and
`pPOSDBConnection`, `pDBStatement`, `pThread`, a static's `spServerThread`, a mutex's `spTraceLock` or
`pQueueMutex`, on a local, a static, a parameter and a member. The ending is exact in its case; a `p` name
with no such ending stays opaque (`dynamic`). A function says what it
returns with `AS HANDLE OF SOCKET` (`DBCONNECTION`, `DBSTATEMENT`, `THREAD`,
`MUTEX`), which astype.ch removes for Harbour. The kinds are one table in
hbtypes.c (`s_aHandleKinds`): the word, the ending and the class.
test176.

#### Scan pipeline

`-GF` invokes [`hb_refTabCollect`](hbreftab.c) which runs three
ordered passes over the file's function list:

1. **Register** — every `FUNCTION`/`PROCEDURE` is added to the table
   with its name and parameter list. This must happen *before* any
   body walks so that source-order doesn't matter: `Main` calling `Foo`
   defined later in the same file works exactly like `Main` calling
   `Foo` from a separate file.
2. **Scan** — each body is walked for by-ref call sites, nilable
   `param != NIL` / `param := NIL` patterns, and `PCount` /
   `HB_PValue` variadic detection. Produces the per-param `R` / `N`
   flags and the function-level `V` flag.
3. **Propagate + refine** — each body is fed to `hb_astPropagate`
   with the populated table as context. This does return-type
   inference for *this* function and call-site parameter-type
   refinement for functions it *calls*. When a call site's inferred
   argument type disagrees with a previously recorded specific type
   for a slot, the slot is frozen as `USUAL` with the `C` flag and a
   warning is printed to stderr.

#### Warnings

Every diagnostic is a `W00nn` line on stderr in the same shape:

```
hbtranspiler: <file>(<line>): warning W0022  Call to 'Foo' passes STRING for parameter 'x' …
```

Scan-phase (`-GF`) warnings are the CI gate — the pipeline refuses to
emit while any is outstanding — so a category is only promoted to a
warning when it is a defect with a definite source fix whose count
can reach zero. Things that are merely *type debt* go to the
`--type-audit` report instead and never gate.

| Code  | Phase | Fires when                                                                 |
|-------|-------|----------------------------------------------------------------------------|
| W0016 | emit  | Unsupported construct (workarea alias, `&macro`, comma operator) — placeholder substituted |
| W0018 | scan  | Call passes more positional args than the declaration takes (the emitter drops the extras). Free functions and method sends on typed receivers, inherited methods through the parent links; variadic callees exempt. The pipeline keeps only what the final pass reports |
| W0019 | pp    | A `--preload-list` header failed to load                                    |
| W0020 | emit  | Call omits `@` on a by-ref parameter. Silence deliberately with `Foo(/*@*/x)` — see the `.hb` emitter section |
| W0021 | scan  | LOCAL / STATIC / MEMVAR / PRIVATE / parameter lacks a Hungarian prefix (exempt names via `--var-types`) |
| W0022 | scan  | Two call sites disagree on a parameter's type — slot frozen as USUAL (`C` flag). Transient mid-convergence hits are filtered against the converged table by the pipeline |
| W0023 | emit  | `@` on an array parameter the callee only mutates element-wise (redundant) |
| W0024 | scan  | Assignment whose RHS type contradicts the lvalue's Hungarian prefix (`cDate := dDate`); for an `i` name, anything that may leave a fraction in it — assigned, passed to an `i` parameter, a compound assignment, a FOR STEP |
| W0025 | scan  | Member name-typed as class X but its call doesn't match X — receiver is probably not an X; rename the member |
| W0026 | scan  | Variable used as an array/hash index but a division/fractional write forces it to stay decimal — wrap with `Int()` or keep decimal |
| W0028 | scan  | ORM member not in the def contract, or mis-cased (`nID` vs `nId`) — never persists at runtime, CS1061 in C# |
| W0029 | scan  | Compound `/=` `%=` `^=` on an integer field — Harbour division is float, result won't fit. (Plain decimal→int writes compile via a `(long)` cast and are audit-only: `ORM-NARROW`) |
| W0030 | scan  | NIL assigned into a value-typed ORM field (CS0037)                          |
| W0031 | scan  | Cross-kind write into an ORM field (`NUMERIC` into a STRING field, CS0029) |
| W0032 | scan  | Message sent to a scalar-named variable (`aLine:nQty`) — rename to `o<…>`   |
| W0033 | scan  | A bare BREAK ends a SWITCH CASE: C's `break`, which Harbour runs as the sequence BREAK — leave the CASE with EXIT |
| W0034 | emit  | THREAD STATIC with an initializer other than NIL, 0 or .F.: a `[ThreadStatic]` field's initializer runs on the first thread only, so another would start with the C# default |
| W0035 | scan  | A hash used with keys its name does not declare: a number as the key of an `h` name, a string as the key of an `hn` one, or a hash of the other kind assigned to it — rename (`hn<...>` for numbers, `h<...>` for strings) or change the key. A declaration whose key kind contradicts the name (`hnX AS STRING HASH`) too, and one whose elements contradict an array name (`acNames AS ARRAY OF INTEGER`) (tests/errors/typed_hash.prg, array_names.prg) |
| W0036 | scan  | An `x` name subscripted by a key that is not a string: C# cannot tell an array from a hash — assign it to an `a`/`h`/`hn` name where the code knows which (a `ValType()` branch), or read a hash whose keys may be either kind with `hb_HGet()` |
| W0037 | scan  | `Self` sends a message neither its class nor an ancestor declares (an ancestor in another file included), on a class that keeps no members in a dynamic bag: Harbour raises "No exported method" when the line runs, C# would go through `((dynamic)this)` and throw there. HBObject's and the VM's own messages (`Init`, `ClassName`, `Super`, `__enum*` …) and ancestors the reftab does not know say nothing; the scan's last pass decides, as for W0018. First found easipos easizvt.prg sending to `::oEasiZVT` for its member oEasiZVTProxy in four methods |
| W0038 | scan  | A FOR EACH variable read after its loop, before it is assigned again: Harbour has restored its value from before the loop, C# keeps the last element — keep what the loop found in a variable of its own (tests/errors/foreach_after.prg) |
| W0039 | scan  | A FOR EACH variable that is an integer by inference only (an `n` name keying an `hn` hash, set from `At()`): C# casts each element to long, dropping a fraction Harbour keeps — name it `i<...>` if the elements are whole numbers. Decided by the scan's last pass, since the types it reads settle over the passes (tests/errors/foreach_integer.prg) |
| W0040 | scan  | A declaration (`AS CLASS X`, `AS ARRAY OF CLASS X`) names a class nothing defines — a program class or an ORM model — or a type parameter (`AS ARRAY OF T`) anywhere but a function's or a method's own parameters, return and locals. Decided by the scan's last pass, when the reftab holds every class (tests/errors/declared_types.prg, generic.prg) |
| W0041 | scan  | A value of another type put where a declaration says otherwise: assigned to a declared variable, put into a declared array (`a[i] := x`, `AAdd( a, x )`) or a record's field, passed to a declared parameter, returned from a declared function; a `{ … }` literal for a record checked by count and field by field, for a declared array element by element; a FIXED array given a plain array, or grown or cut (AAdd, ASize, hb_ADel, hb_AIns); a typed list (an array of strings, whole numbers or numbers, or of those, declared or named `ac`/`ai`/`an`) given a plain array, and a plain array passed to a parameter other calls made a typed list, a FIXED array or a record (an undeclared `a` parameter given one becomes one), a `{ … }` literal argument checked element by element, as the emitter makes it the parameter's own list; a value of unknown type passed to a parameter declared, or made by other calls, a typed list (C# converts it at run time and throws unless it holds one); a typed list given to a plain array (a variable, a file static by its C# field's type, a parameter its callers left plain), which C# holds as a `List<dynamic>`; a decimal put into a `List<long>`, a literal's included; a call that may leave NIL in a `List<long>` or a `List<decimal>` (ASize, ADel, AIns, hb_ADel/hb_AIns without lAutoSize .T.); at a call to a generic function, an argument that would bind T otherwise than the call does, or a FIXED array for a `List<T>`. A subclass is accepted where its parent is declared, the parent where a subclass is (a downcast, which the emitter casts), and a value of unknown type passes, but at a typed list's parameter. Decided by the scan's last pass (tests/errors/declared_types.prg, fixed_record.prg, typed_list.prg, list_escape.prg, generic.prg, array_names.prg) A decimal put into a record's whole-number field in a `{ … }` literal is one too (the record's constructor takes a `long`), as a decimal into a `List<long>` is; an `IIF()` of two whole numbers is whole. |
| W0042 | pp    | A `#ifdef`, `#ifndef` or `defined()` asks about a name a header the file includes might define, and the transpiler cannot find that header on its include path, so it cannot answer as Harbour would; it takes the name for undefined. Give the transpiler the directories the build finds headers in (see [Preprocessor conditionals](#preprocessor-conditionals); tests/errors/cond_unread.prg) |
| W0043 | scan  | A value parameter with no default of its own, which some caller leaves out (past its last argument, a gap, NIL), handed on to a parameter that declares one: Harbour passes NIL and the callee's default applies, C# passes the type's zero, 0, .F. or an empty date (EasiPOS's MCNameNumber() made the receipt say POS 00). Silent when the callee's default is 0 or .F. itself, or the routine reassigns or NIL-tests the parameter. The fix is the same default declared on the parameter. A send to a receiver of unknown class is not checked: there is no callee row to read. Decided by the scan's last pass, since the omissions gather over every caller (reftab pflags `O`, `Z`; tests/errors/omitted_default.prg) |
| W0044 | scan  | An `x` name, which may hold NIL, passed to a value parameter whose declared default is a C# constant on the signature (by value, after the last by-ref parameter; pflag `L`): NIL cannot be converted to it, a run-time error in C#, where Harbour's default took it (EasiPOS's FnOpenTable() handed FSMTender() a NIL panel). The fix is to pass the value meant. Decided by the scan's last pass (tests/errors/omitted_default.prg) |
| W0045 | reconcile | Two builds of one program give a parameter of a routine both compile types that do not merge (two classes with no common ancestor, a scalar and a class): one C# signature serves both builds, so the slot falls back to USUAL (dynamic). Reported by `--reconcile` (see [Two builds, one signature](#two-builds-one-signature---reconcile)), which then exits 1. The fix is in the callers, or a declared type on the parameter (tests/errors/reconcile_*.prg) |
| W0046 | scan  | A shape read by a string literal key it does not declare. A record read as an array: a subscript that is not a constant (a whole-number literal or a `#define` of one) or is past the last field; Len(), AScan(), AEval(), ACopy(), AClone(), ASort(), ATail(), AAdd(), ASize(), hb_ADel(), hb_AIns() or AFill() given one; FOR EACH over one. A record is a plain C# class of its fields, so the fix is the position by name, the FIXED array that holds the rows, or a declaration on the holder (tests/errors/fixed_record.prg) |
| W0047 | scan  | A member read off an element of a list of a class (`aBuffer[i]:iFlags`, aBuffer a `List<TranLine>`) that neither that class nor an ancestor declares: a subclass's member, which the element in C# has not. Give the element to a variable named or declared for the subclass first, which is the cast, or read it through a function that returns it as one (tests/errors/class_list_member.prg) |
| W0050 | scan  | A declaration that writes CHARACTER (or an abbreviation of it down to CHAR) in any form: `AS CHARACTER`, `ARRAY OF CHARACTER`, `CHARACTER HASH`, `HASH OF CHARACTER`, a member's, a record field's, a return. Harbour reads it as STRING, so the type is right; the word is not (Alex, 2026-11-24). Fix: write STRING. Once a line (tests/errors/character_decl.prg) |
| W0051 | scan  | `@Name()` of a function this build does not define: not one of the file, the reftab's, the runtime's or a library's. The emitter names a function it knows through `nameof()`, which the C# compiler checks; this one would be a string `FuncPtr()` looks up when the line runs, and throws on. Usually a routine guarded `#ifndef __HB_TRANSPILER__` whose reference was left outside the guard: guard the reference too, or give the C# build the routine. Decided by the scan's last pass. |
| W0052 | scan  | A date less a value of no known type (`Date() - aX[ i ]`, an `x` name, a function with no declared return), or such a value less a date. Harbour decides when the line runs: a date less a date is a number of days, a date less a number a date. The emitter must choose: it writes `d.AddDays( -(int) x )` for the first and a plain `-` for the second, and the C# fails as the line runs when the value is a date. Hold the value in a typed local first (`dX`, `iX`). Decided by the scan's last pass. |
| W0049 | scan  | A call that leaves out, or passes NIL for, a parameter that is a type parameter by itself (`xDefault AS T`): that argument says what type the call answers, and without it C# has none for T. Pass the default the caller wants: `""`, `0`, `0.00`, `.F.`, `{}` (tests/errors/generic.prg) |
| W0048 | scan  | A local, static, parameter or member named `h<X>` (a static's `sh<X>`): the name does not say what the hash is keyed by. Fix: `hc<X>` for strings, `hn<X>` for numbers (Alex, 2026-11-18). The variable is still taken as keyed by strings. |

**One error of the transpiler's own, E0100: a single `=`.** Harbour
reads `=` three ways: `x = 5` standing as a statement assigns, `FOR i =
1` assigns the counter, and inside an expression `a = b` compares — on
strings following SET EXACT (trailing spaces ignored under ON, a prefix
match under OFF), which C#'s exact `==` does not reproduce. The source
writes `:=` and `==` (Alex, 2026-09-19), so every `=` fails the file at
its line, in every mode, as a syntax error would:

```
file.prg(6) Error E0100  '=' as a comparison: write '==' ('=' on strings follows SET EXACT)
```

The check sits in the grammar actions of `harbour.yyc`
(`hb_astEqualSign`, hbast.c): the AST cannot tell `x = 5` from `x := 5`,
both are HB_EO_ASSIGN. `!=` / `<>` / `#` stay allowed — the C# emits
them exact, `!( a == b )`. E0100 lies past the end of Harbour's own
error table (hbgenerr.c, which the stock compiler shares), so the
message goes out through the same hook with its own number.

**E0101: an error block in `BEGIN SEQUENCE WITH` other than the break
idiom.** `WITH <block>` makes the block the error block for everything
the body runs. C# has no error block to install for a stretch of code
and needs none for `{ |e| break(e) }` (or `{ || break() }`), which sends
any runtime error to RECOVER — an ordinary catch of every exception —
and that is the only form the corpus writes. Any other block fails the
file at its line (Alex, 2026-09-22), checked as the grammar hands the
block to the AST (`hb_astSeqWith`, hbast.c):

```
file.prg(8) Error E0101  BEGIN SEQUENCE WITH takes only { |e| break(e) } or { || break() }
```

One consequence is ruled divergent: Harbour's WITH block stays the error
block inside a plain sequence the body enters, so an error there BREAKs
to that inner sequence, where C# sends it to the WITH one. No WITH body
in EasiPOS enters a sequence.

**Tracebacks: which frames count.** A runtime error that reaches the top
of a thread goes to the error block from `RunEntry`'s exception filter,
which runs before C# unwinds the stack, so the handler sees the stack
where the error happened. `ProcName()` / `ProcLine()` / `ProcFile()`
(`CallerFrame`, HbRuntime.Process.cs) count as routines the program's
functions and methods, codeblocks (`(b)Routine`) and HbRuntime's public
functions, and skip the rest: frames with no declaring type (the call
sites behind `dynamic`), `System.*` / `Microsoft.*` (reflection, the DLR,
.NET's exception dispatch) and methods marked `[StackTraceHidden]`. So
DefError's `Stack2Str(4)` in EASIERR.ATL starts at the routine that
failed, as it does under Harbour. **A new HbRuntime helper that calls
program code — a codeblock, a callback, a launcher — must be marked
`[StackTraceHidden]`**, as `RunEntry`, `LaunchError`, `InvokeBlock`,
FuncPtr()'s function and hb_threadStart()'s thread start are, or it
appears in every traceback taken through it. **And it calls the code
directly, never through `MethodInfo.Invoke`:** reflection's first calls
of a method go through the runtime's native invoke, which rethrows an
exception from its own frame, so the filter saw the stack only from
there up (an error in a thread named only `FuncPtr`). InvokeBlock() and
FuncPtr() call through a delegate compiled once per delegate type or
method; only arguments reflection would convert still go through it
(test158).

**W0022 in detail.** When two call sites refine the same parameter
slot to incompatible specific types, `-GF` emits one warning per
conflict:

```
hbtranspiler: foo.prg(7): warning W0022  Call to 'Foo' passes STRING
  for parameter 'x' but earlier sites had a different type —
  downgrading to USUAL
```

The `C` flag is set so the slot is frozen — later refinements are
silently ignored, and no repeat warnings are emitted. In the persisted
table the slot will show as e.g. `x:USUAL:C`.

Most conflicts indicate either genuinely polymorphic parameters
(`Transform(x, cPic)` where `x` can be anything) or a bug in the
source. Review each warning and, if the slot really is polymorphic,
the `C` flag already does the right thing by leaving it as `dynamic`
in the output.

Two different *classes* meeting in one slot are not a conflict when
they share an ancestor: the refiner walks the reftab's INHERIT chain
and widens the slot to the nearest common class (test79). ORM def
classes have no source INHERIT — they are `hbClass()` runtime tables —
so `fieldtypes.tsv` carries their parents instead: the family bases
(`TableIndexTable → TableFieldsBase`, test85) and, for every other model
and family base, `OrmTable`, the base the generated C# models derive
from. `BrowseDialog:New`'s `oOrmTable`, fed a `PLUTable` here and a
`CustomerTable` there, therefore types as `OrmTable`; a table-specific
member on it is then a C# error, which is the point.

An `a` slot and the array family (plan C12 / C16, the def files): a
record or a FIXED array arriving at a slot the prefix typed `ARRAY` is
adopted, as an `a` local adopts one; a plain `ARRAY` arriving at a record
or FIXED slot is the weak form of what the slot holds, as OBJECT is of a
class and HASH of HASHC, and leaves it; a class the reftab does not know
yet is left to the pass that knows it, since a cold scan's first pass
walks the files in path order and met `TestOrmDef`'s FileDef before
filedef.prg's RECORD; and re-registering the function at the start of
its file's scan keeps the record over the prefix's ARRAY, as it keeps a
FIXED<T> or a HASHC<T>. Without the three, a chain of def-passing
routines (ConstructORMTable, OpenDefinition, DefinitionParts) froze at
`ARRAY:C` on the first pass and never healed, and a body was checked and
emitted with the weak type its callers had already refined away. A holder
nobody typed that really passes a `List<dynamic>` where a FileDef goes is
the C# build's CS1503, at the call, pointing at the holder to declare.

---

## Type system

Harbour is dynamically typed. C# is statically typed. The transpiler
bridges this with **five passes** of inference, all driven by
[`hb_astPropagate`](hbtypes.c):

1. **Seed from declarations** — `LOCAL x := 5` infers `NUMERIC` from
   the literal; `LOCAL cFoo` infers `STRING` from the Hungarian prefix.
2. **Intra-function propagation** — walk the body looking at
   assignments. `cFoo := SomeFunc(x)` propagates `SomeFunc`'s return
   type back into `cFoo`. Iterates until fixed point.
3. **Update LOCAL/STATIC nodes** — refined types are written back into
   the AST so the emitter sees them.
4. **Return type inference** — walks `RETURN` statements and computes
   the function's return type. Arithmetic operators (`*`, `/`, `%`,
   `^`, `-`) are treated as unconditionally NUMERIC since they have
   no non-arithmetic meaning in Harbour. `+` remains polymorphic
   (string / numeric / date).
5. **Call-site parameter refinement** — walks every call site and
   refines callee parameter types in the `hbreftab.tab`-backed table.
   This is where cross-file type flow happens: typing `Main`'s
   `QuadrupleIt(5)` refines `QuadrupleIt:n` to `NUMERIC`, which in
   turn refines `DoubleIt:n` when the type inferencer later sees
   `DoubleIt(n)` inside `QuadrupleIt`'s body.

Calls to functions in `hbfuncs.tab` (standard library) or
`hbreftab.tab` (user-defined) contribute their declared return type
back into the caller's inference.

Between passes 2 and 3 sits **Pass 2.5 — INTEGER candidacy**. A
LOCAL/STATIC whose numeric life is index-shaped (array subscripts,
`HASHN` keys, `FOR` bounds, `Len()` results) or that flows into an
INTEGER sink (an `AS INTEGER` member or an int/long ORM field)
upgrades `NUMERIC` → `INTEGER` (C# `long`; `long` widens to `decimal`
implicitly so every consumer boundary is free). Fractional writes and
compound `/=` `%=` `^=` disqualify; an index-used variable that a
disqualifier forces back to decimal gets **W0026** rather than a
silent demotion. Parameters are not candidates — their type is the
reftab slot, which merges across callers. A `SWITCH` subject stays a
decimal only when a case label is not whole (C# wants the two alike);
a file static counts in a whole expression as a local does. A candidate set from another
(`j := i + 1`, `FOR k := j + 1 TO …`) is whole only once that one is,
so the pass repeats, reading the writes again with what was earned,
until nothing more is (test177). See
[test78.prg](tests/test78.prg).

**Receivers.** For `a:b:c` the class of the receiver is resolved by
[`hb_astResolveRecvClass`](hbtypes.c): variables via the type
environment, nested chains via the class-typed member registry
(`POSStatus::oClerk` → `Clerk`), depth-capped at 3 and using *only*
reftab hash lookups. It deliberately does not recurse into
`hb_astInferExprType` — that form once took the scan from 0.08 s to
60 s per file. `HB_DEFAULT(@param, ConstructORMTable(XxxDef()))` in a
body types the parameter as the model `XxxTable` (only upgrading an
OBJECT/USUAL slot, never overriding a caller's class).

A receiver that is the class constructor call itself —
`Sconce():New(oLantern, "hall")` — is a FUNCALL no return-type table
knows (a CLASS is not a function row), and until test93 no constructor
was ever refined from its callers: 0 of 18 Dialog `New` methods in the
easipos corpus had a typed slot while 804 free-function slots were
typed `Transaction`. The refinement walker now types a `Class()`
receiver as the class, as the emitter already did for the same shape
(test90). Both that rule and the older one — a local initialised by
`X():New()` / `X():Init()` is an X — apply only to a name the reftab
knows as a class. `hbClass():New(…)` and `TOleAuto():New(…)` are RTL
class functions whose `New` returns a runtime object; typing the
local `hbClass` named a C# type that does not exist (CS0246), so
those fall through to the Hungarian prefix and stay `dynamic`
(test103).

Anything still unknown after all passes ends up as `dynamic` in the
C# output.

### ORM def-class typing

EasiPOS tables are defined by `filedefinitions/*def.prg` factories
(`function DepartmentDef(cPath)`) pairing a field array
(`{ "DEPTNO", "N", len, dec }`) with an `shHash` mapping DB fields to
Hungarian accessors (`"DEPTNO" => "nNo"`). `gen_fieldtypes.py` (in
easipos-transpiled) joins them into `fieldtypes.tsv`:

```
Class<TAB>accessor<TAB>cstype<TAB>DBFIELD<TAB>len<TAB>dec<TAB>deffile
ClerkTable       cDallasKey  string  DALLASKEY  24  0  clerkdef.prg
ADTArchiveTable  =inherit    ArchiveBase  -  0  0  -
ClerkDef         =model      ClerkTable  -  0  0  -
OrmTable         Append      method  -  0  0  ormsql.prg
```

`cstype` is `int|long|decimal|string|bool|date|timestamp`; `dec=0`
numerics are `long`. **The models are named after their factories:**
`<Stem>Def` builds `<Stem>Table` (Alex, 2026-09-28), a stem that
already ends in "Table" keeping it (`CashSaleTableDef` builds
`CashSaleTable`, `TableDef` builds `TableTable`); an `=model` row
records each pair (`hb_fieldTypesModelOf()`), and a map without them
names the model after its factory, as before. With `--fieldtypes`
loaded, `ConstructORMTable(XxxDef())` types as the model `XxxTable`,
member reads resolve through the map (long → `INTEGER`, decimal →
`NUMERIC`, …), and the emitter writes `new XxxTable(XxxDef(), ...)`
against generated model classes that inherit an `OrmTable` base, their
constructors taking the definition as `List<dynamic>?` and the three
switches as `bool?`. A variable, member or parameter named after a model
is typed by its name (`oClerkTable` is a `ClerkTable`,
`hb_fieldTypesModelCanon()`); OrmTable and the family bases are not,
since the generic `oOrmTable` holds any table and code reads a model's
own fields through it (test133). **Family bases**: factories
that share a field static (the four index defs, the five detail defs)
get a synthetic base (`TableFieldsBase`, `TableDetailBase`, …) via
`=inherit` rows, so a parameter fed several sibling classes widens to
the typed base instead of `USUAL`. Base-surface rows (`OrmTable
Append method`) keep base-class calls from false-positiving W0028; a
SQLtTable member declared with no TYPE is written `dynamic` (`OrmTable
pDBConnection dynamic`), which says it exists and nothing of its type, so a write
to it through a receiver typed SQLtTable is neither W0028 nor, for NIL,
W0030. `array` and `hash` are SQLtTable's own `TYPE Array` / `TYPE Hash`
members.
Tests: [test83.prg](tests/test83.prg), [test85.prg](tests/test85.prg).

### Type mapping

| Harbour type      | Hungarian prefix       | C#                                  |
|-------------------|------------------------|--------------------------------------|
| `NUMERIC`         | `nQty`                 | `decimal`                            |
| `INTEGER`         | *(inferred, or `AS INTEGER`)* | `long` — the single integral tier; Harbour integers are 64-bit, so there is no `int`/`AS LONG` distinction. Legacy `as int` members mean the same thing. |
| `STRING`          | `cName`                | `string`                             |
| `LOGICAL`         | `lOk`                  | `bool`                               |
| `DATE`            | `dPosted`              | `DateOnly`                           |
| `TIMESTAMP`       | `tStamp`               | `DateTime`                           |
| `ARRAY`           | `aLines`               | `List<dynamic>` — one object every holder shares, grown and shrunk in place (test125) |
| `FIXED<T>`        | *(`AS FIXED ARRAY OF …`)* | `T[]` — an array fixed in length, its elements a record's class or a scalar: built once, read by position, never grown (test155) |
| *a record* `X`    | *(`RECORD X( … )`, `AS RECORD X`)* | `X`, a plain sealed class of the record's fields with a positional constructor; a constant subscript is the field (test155) |
| *a shape* `X`     | *(`SHAPE X( … )`, `AS SHAPE X`; `AS SHAPE` is `HbShape`)* | `X`, a sealed class of a field per key on `HbShape`; a string literal subscript is the field (test186) |
| `HASHC<T>` / `HASHN<T>` | *(`AS HASH OF …`, `AS INTEGER HASH OF …`)* | `OrderedDictionary<string, T>` / `OrderedDictionary<long, T>` — a hash whose values are typed in storage (a record, a class, a scalar, an array); `AS STRING HASH` / `AS INTEGER HASH` alone declare the keys, values dynamic (test156) |
| `HASH` / `HASHC`  | `hConfig`              | `OrderedDictionary<string, dynamic>` (keyed by strings, what an `h` name declares; .NET 9's, which keeps Harbour's insertion order across deletes — test113) |
| `HASHN`           | `hnByRecNo`            | `OrderedDictionary<long, dynamic>` — keyed by numbers, what an `hn` / `shn` name declares (Alex, 2026-09-27; test127): integer ids, the subscript casts the key `(long)`. A key of the other kind is W0035. The keys an `x` or untyped name's hash is used with still decide it (test76) |
| `OBJECT`          | `oTable`               | `dynamic`  *(messages bind via the DLR; or a class name when the refTab knows it)* |
| `BLOCK`           | `bAction`, `pParser` (a handle of no typed kind), `fCallback` | `dynamic`; a codeblock itself is a typed `Func<…>` (test141) |
| `USUAL` / unknown | `xValue`               | `dynamic`                            |

The **Hungarian prefix** column is the variable-naming convention the
[`hb_astTypeForPrefixChar`](hbtypes.c) inferencer reads as a fallback
when the reftab has no refined type for a slot. Two prefixes share the
`BLOCK` row: `p` (an opaque handle — a DB / socket / statement
pointer, or an `@FuncName()` reference) and `f` (a function-pointer
variable). Both are callable-or-opaque, which `dynamic` covers — it
dispatches calls through the DLR and stores handles transparently.

**Class-suffix promotion for `o` / `so` prefixes.** When the suffix
after the `o`- prefix (or the easipos STATIC `so`- prefix) matches a
class name registered in the reftab, the generic `OBJECT` → `dynamic`
fallback is replaced with the specific class. `LOCAL oTransaction`
resolves to `Transaction`, `STATIC soRmComm` to `RmComm`, etc. — a
free static-C# binding without a `:= Transaction():New()` seed
allocation, and without the DLR-dispatch overhead. Names whose suffix
doesn't match a registered class (`oLine`, `oRow`, …) fall through to
the generic `OBJECT` / `dynamic` behaviour unchanged. See
[test74.prg](tests/test74.prg).

Nilable parameters (those the body compares to or assigns `NIL`) are
emitted with `?` appended: `decimal?`, `string?`, etc. Non-nilable
slots stay fully strongly typed.

### `NIL` semantics

Harbour's `NIL` is a value any variable can hold. C#'s `decimal` (and
other value types) cannot hold `null` without the `?` modifier.

The scanner detects three idioms inside a function body:
- `param == NIL` / `param = NIL`
- `param != NIL`
- `param := NIL`

and marks the affected parameter as nilable in the table (`N` flag).
The C# emitter then renders that parameter as `T?` and defaults it to
`null` instead of `default`, preserving the Harbour NIL semantics.

Example: a parameter `nB` that the body compares to NIL:

```harbour
PROCEDURE Fred( nA, nB, nC )
   IF nB != NIL
      ? "got nB"
   ENDIF
RETURN
```

becomes

```csharp
public static void Fred(decimal nA = default, decimal? nB = null, decimal? nC = null)
{
    if (nB != null) { QOut("got nB"); }
    ...
}
```

`nA` (never compared to NIL) stays strongly typed. `nB` and `nC` are
nullable. The standard idiom `IF param != NIL` now translates correctly.

The `HbRuntime.Str()` overload accepts `decimal?` explicitly so
nilable NUMERIC parameters can be passed without an explicit cast.
Other `HbRuntime` helpers will need similar widening as real-world
code exercises them.

See [test18.prg](tests/test18.prg) for the full demo.

**Strict value slots.** The `N` flag is refused for a value-typed
Hungarian parameter — `n`/`i`/`l`/`d`/`t` — even when the body has a NIL
guard (`hb_refTabSetNilable`). The name is the type contract: such a
parameter is a number / logical / date, never NIL, and making it `T?`
put a `decimal? → decimal` CS1503 on every typed call site downstream.
See [test53.prg](tests/test53.prg).

**Declared defaults.** That leaves the optional-parameter idiom —
`DEFAULT lLoud TO .T.` (common.ch expands it to
`IF lLoud == NIL ; lLoud := .T. ; END`) or `hb_default(@lLoud, .T.)` —
whose guard can never fire on a strict value slot: `lLoud == null` is
always false for a `bool` (CS0472 / CS8073), and a caller that omits
the argument silently gets `default` — `false`, `0`, `0001-01-01` —
where Harbour gives the declared value. In the easipos corpus that was
223 compiler warnings and, with no warning at all, 135
`hb_default(ref lX, …)` calls whose null check never fires. The emitter
now reads a top-level `DEFAULT` / `hb_default` on a strict value slot
as the declaration it is. When the value is a C# constant (`.T.`/`.F.`,
a numeric literal, a defines-map member) and the slot sits after the
function's last by-ref parameter, it becomes the parameter's default —
`bool lLoud = true` — and the dead guard is dropped from the body. See
[test87.prg](tests/test87.prg).

When no C# default can carry it — the value is an expression
(`hb_default(@nIndex, oTransaction:GetSaleIndex() + 1)`, `DEFAULT
dArchive TO Date()`), or the slot sits at or before a `ref` parameter,
where C# allows no default at all — the slot goes **nullable at the
boundary only**:

```csharp
public static void IncBuffIdx(…, decimal nLineType = default, decimal? nIndex = null)
{
    TextTranLine oTextLine = default;

    decimal nIndex_ = nIndex ?? oTransaction.GetSaleIndex() + 1;   // where the DEFAULT stood
    … every later reference to nIndex emits nIndex_ …
```

The parameter keeps its Harbour name, so named-argument callers are
unaffected; the normalising local is emitted at the `DEFAULT`'s own
position, not hoisted, so a default that reads an earlier LOCAL keeps
its evaluation order and `??` short-circuits exactly as the guard did;
a reference *before* the `DEFAULT` still sees `T?` and fails typed use,
which is the right signal. An explicit `NIL` argument takes the default
too, as in Harbour. Only top-level statements qualify — a `DEFAULT`
nested in an `IF` is conditional and stays where it is — and by-ref
slots are excluded (the caller's variable would have to be `T?`).
The scan records every declared default as pflag `D`, which is how a
caller in another file knows to pad `default(T?)` — null — rather than
the value-type zero into an omitted pre-ref slot (`Tally( , @n )` →
`Tally(default(decimal?), ref n)`); the short overload forwards null
the same way. A gap *after* the last `ref` switches the later
arguments to named form (`Accrue(ref nTot, nTimes: 2)`) so the
canonical's own default applies. See [test88.prg](tests/test88.prg).
Guards on nilable (reference-typed) slots are untouched throughout.

### How a variable gets its type — the ladder

The passes above are the machinery; this is the order in which a
single variable's C# type is decided, from the weakest evidence to the
strongest. Later rungs override earlier ones.

1. **The Hungarian prefix** is the default for every local, parameter
   and member: `n` `decimal`, `i` `long` (a whole number: a count, an
   index, an integer flag), `c` `string`, `l` `bool`, `d` `DateOnly`,
   `t` `DateTime`, `a` `List<dynamic>`, `hc` `OrderedDictionary<string, dynamic>`
   (a hash keyed by strings; a bare `h` says nothing of its keys, is
   taken the same and is W0048), `hn` `OrderedDictionary<long, dynamic>` (keyed
   by numbers; an `hn` name beats an empty `{ => }` initializer, as `i`
   beats a number), `an`, `ai`, `ac` and `al` before a capital (a static's
   `san`, `sai`, `sac`, `sal`) a `List<decimal>`, `List<long>`,
   `List<string>` and `List<bool>`
   — an array name, a declaration as `AS ARRAY OF NUMERIC`, `INTEGER` and
   `CHARACTER` are (Typed lists, below),
   `o` the class of that name when one exists (`oTransaction` →
   `Transaction`, `oClerkTable` → the ORM model `ClerkTable`) and
   `dynamic` otherwise, `x` `dynamic` on purpose.
   A name that lies about its contents is a bug (W0021 / W0024).
   An `i` name is the prefix that also beats a numeric initialiser
   (`local iLen := Len( a )` is `long`); a decimal written into one, or
   passed to an `i` parameter, is cast `(long)`, and a value that may
   hold a fraction — a division, a power, a literal with decimals — is
   W0024, so the source says `Int()` (test120). The same goes for such a
   value passed to an `i` parameter, a compound assignment of one, a FOR
   STEP of one on an `i` counter, and `/=` or `^=` whatever the right
   side (C#'s `long /= long` is integer division)
   (`tests/errors/integer_fraction.prg`).
2. **A declaration** overrides the prefix: `AS INTEGER` is `long` and
   is the only integral annotation; `AS <type>`; a `VAR o<Class>`
   member is name-seeded to that class, and so is an `o<Class>`
   parameter that no caller refines (test133).
   **`AS CLASS X` and `AS ARRAY OF …`** (plan C11, Alex, 2026-10-01) are
   declarations where the name cannot say more — a generic `oLine`, a
   member holding TranLines. They go on a local, a parameter, a file or
   routine static, a class member (`VAR`), a function's return
   (`FUNCTION f( … ) AS CLASS X`) and a method's (`METHOD M() AS …` in the
   class body, or on its own line before its class, `METHOD M() AS CLASS
   X CLASS Y`, which wins: test171), and nothing in the body moves them: an assignment, a
   caller's argument (pflag `T`), a RETURN. `AS ARRAY OF CLASS X` (not `AS
   ARRAY OF X`: Harbour's syntax) and `AS ARRAY OF STRING` (NUMERIC,
   INTEGER, LOGICAL, DATE, ARRAY, and an array of arrays, `AS ARRAY OF
   ARRAY OF STRING`: sqlite3_get_table()'s rows; CHARACTER, Harbour's
   other name for STRING, reads the same) type an array's
   elements; INTEGER and the nested form are no Harbour type, so the lexer
   composes them as it does a typed hash (test163). A list of a class
   of the program is a `List<X>`, typed storage as a list of records is
   (hb_refTabIsListClass, test169): EasiPOS's dialog fields and its
   transaction buffer, a `List<TranLine>`. A `List<Child>` is no
   `List<Parent>`, so a list is declared the class its users agree on. An
   element given to a variable named or declared for a subclass is cast
   (`oItemTranLine := aBuffer[ i ]`, test138); a member only a subclass
   declares is not read off an element, which C# refuses, and a FOR
   EACH variable over it is an X. The element type lives only where the
   source declares it: into anything undeclared (an assignment, an
   argument to an undeclared parameter, an undeclared function's RETURN)
   an ARRAY OF X is a plain array again, or one later assignment of an
   untyped array would leave a name claiming X.
   **Typed lists** (plan C12, test163, test164, test166) are the exception:
   an array of strings, of whole numbers or of numbers, or of such arrays
   (`AS ARRAY OF STRING`, `AS ARRAY OF INTEGER`, `AS ARRAY OF NUMERIC`,
   `AS ARRAY OF ARRAY OF STRING`), is stored typed, a
   `List<string>`, a `List<long>`, a `List<decimal>` or a
   `List<List<string>>`, so C# checks what goes in as well as what comes
   out. **An array name declares one**: `an`, `ai`, `ac` and `al` (logicals,
   test173) before a capital (a static's `san`, `sai`, `sac`, `sal`) are a
   declaration on a local, a static,
   a parameter, a member and a record's field, exactly as `AS ARRAY OF
   NUMERIC`, `INTEGER` and `CHARACTER` are (hb_astArrayNameType, read where
   each declaration is: hb_compVariableAdd, the class and record parsers),
   and a declaration that contradicts the name (`acNames AS ARRAY OF
   INTEGER`) is W0035; a FIXED array of the same elements does not. NIL in
   a `List<string>` is null; a `List<long>` or a `List<decimal>` cannot hold
   it, so a call that may leave NIL in one (ASize(), ADel(), AIns(),
   hb_ADel() without lAutoSize `.T.`, hb_AIns() without a value and `.T.`)
   is W0041, as is a decimal put into a `List<long>`, by AAdd() or in a
   literal (AAdd() binds at run time, where it would throw).
   These writes are checked again after inference, for an undeclared local
   the scan made a typed list (a StrToArr() result assigned to it), since
   the declaration check runs before it. A local given a typed list, a
   FIXED array or a record and another value is `dynamic`, frozen there
   (hb_typeEnvFreezeMixed()): the C# list types take neither, and
   unfrozen the two writes flipped its type for ever (test164). Like a FIXED array, a typed list is what the
   value is wherever it goes: an undeclared `a` local or `a` parameter
   given one becomes one (a later plain array leaves it dynamic), as does
   an undeclared function returning one; its literals are typed (`new
   List<string> { … }`, `{}` the empty list, a member's `INIT {}` too); and
   a plain array or a value of another type put where one is declared is
   W0041, as C# takes neither, and so is a plain array passed to a
   parameter other calls made one, decided on the scan's last pass (the
   reftab keeps the slot, a plain array its weak form while the scan
   converges): a `{ … }` literal is checked element by element there, as
   the emitter makes it the parameter's list. A value of unknown type
   passed to such a parameter is W0041 too: C# converts it at run time,
   and a plain array, which is what one nearly always is, throws (a report
   row reaching AAccess() through `dynamic`; a helper given lists of
   different kinds is generic instead). The other way, a typed list given
   to a plain array (a variable, a file static by its C# field's type, a
   parameter its callers left plain) is W0041: C# holds a `List<dynamic>`
   there, which takes no `List<string>`, failing the build or, through
   `dynamic` (AClone() returns one), the run. A `dynamic` variable, member
   or parameter holds a typed list as it is (ToString() reads it so); an
   element of a plain array or a hash's value is the audit's LIST-SLOT,
   since it throws only where something reads it back as a plain array.
   A value in a shape's literal goes to its key's declared type, so a
   typed list under a key declared as that list is no row, and one under
   a key declared a plain `ARRAY` is W0041 (tests/errors,
   audit_list_slot.prg).
   An assignment inside an expression (`Len( a := f() )`, `IF ( n := At(
   … ) ) > 0`) types its variable as the same assignment made a statement
   does. `Array( n )` given to a typed list, and `LOCAL acNames[ n ]`, is
   that list (HbRuntime's `ArrayOf<T>( n )`, test167): n blanks of its
   element type, zero for a number and null for a string, where Harbour's
   elements are NIL until filled, so the routine fills a number list
   before it reads it. The literal default of hb_default( @a, {} )
   and hb_defaultValue( x, {} ) is the value's own type. HbRuntime's array
   functions take any IList: ASize() pads a typed list with null, a
   List<string>'s NIL; AClone() gives back a copy of the same type; AAdd(),
   AFill() and hb_AIns() convert a number to a `List<long>`'s or a
   `List<decimal>`'s element type, as a C# assignment would (a whole number
   only into a `List<long>`), and hb_ADel() and hb_AIns() with lAutoSize
   open and close a value list's slot with its zero, never NIL. A class nothing defines is
   W0040; a value of another type put where a declaration says otherwise
   is W0041 (a subclass is accepted, and a value of unknown type passes,
   converted at run time as before) (test136).
   **Generic functions** (plan C12, test165): `AS ARRAY OF T`, T one
   capital letter, on a FUNCTION's parameters, its return and its locals
   is a type parameter, ARRAY<T>, and the function a generic C# method:
   `FUNCTION AJoin( aArray AS ARRAY OF T, aJoin AS ARRAY OF T ) AS ARRAY
   OF T` is `List<T> AJoin<T>( List<T> aArray, List<T> aJoin )`, so one
   function serves a `List<long>`, a `List<string>`, a list of lists and
   a plain `List<dynamic>`, and C# checks each call. Harbour sees AS ARRAY
   (astype.ch). A call binds T from the arguments passed for its ARRAY<T>
   parameters, the first that says winning (hb_astTypeParamBindArg): a
   typed list to its element type, the caller's own ARRAY<U> to U, any
   other List to USUAL, which C# makes `dynamic`. ARRAY<T> read at that
   call is the list T is bound to (hb_astTypeParamSubst): a literal
   argument, `{}` too, is built as that list, and the call's result is
   that list, so `aAll := AJoin( aIds, { 5 } )` makes aAll a `List<long>`;
   bound to USUAL or not at all, a plain ARRAY. The scan (hb_typeEnvCallBind)
   and the emitter (hb_csCallBind) bind the same way, each reading the
   arguments' types its own way. An argument that would bind T otherwise
   than the call does, or a FIXED array (a C# array, no List), is W0041,
   as is a decimal in a literal for a `List<long>`, anywhere. T anywhere
   else (nested, `ARRAY OF ARRAY OF T`; on a member) is W0040.
   A generic function cannot be reached by name at run time (FuncPtr, a
   macro), as .NET cannot invoke an open generic method.
   **T by itself** (plan C22, test184): `AS T` on a parameter and on the
   return, `FUNCTION AAccess( aArray AS ARRAY OF T, iIndex, xDefault AS
   T ) AS T`, is `T AAccess<T>( List<T> aArray, long iIndex, T xDefault
   )`: the function answers a value of the type its caller's default
   has. A call binds T by that argument's own type, a whole literal to
   INTEGER, and the emitter writes it `0L`, since C# would make T an int
   of `0`. What the function returns that is not a T of its own (a
   hash's value, a plain array's element) goes through
   `HbRuntime.HbAs<T>()`: a T as it is, NIL the type's zero for a
   number or a logical, a whole decimal for a whole T, and an
   InvalidCastException for a fraction there, so a caller that reads
   money passes `0.00`. The default is always passed: left out or NIL it
   is W0049, C# having no type for T. Harbour sees no declaration
   (astype.ch's `AS T`). **A method declares T as a function does**
   (test185): `METHOD Take( cKey, xDefault AS T ) AS T CLASS X` is
   `public virtual T Take<T>( string cKey, T xDefault )`, the method
   generic and its class not. What a send of it answers is the
   argument's type, which C# works out; the emitter takes it for any
   type (hb_refTabReturnType gives USUAL for a method's T), so a whole
   target gets a cast it does not need, `(long)( Take( "n", 0L ) )`.
   **A downcast** (test137): a name or a declaration of a subclass given a
   value of its parent keeps its class. That is the typed view, `oItemTranLine
   := oLine` after `oLine:nType == ITEM`, in every position: a local, its
   initialiser, a parameter named (`oItemTranLine`) or declared (`AS CLASS
   ItemTranLine`) the subclass, a member declared it, a function declared
   returning it. The name or the declaration is the claim, and C# needs the
   cast Harbour has no way to write, so the emitter writes it (`oItemTranLine
   = (ItemTranLine)oLine;`, `Price( (ItemTranLine)oLine )`, `return
   (ItemTranLine)oLine;`), and for an element of a list of a class
   (`oItemTranLine = (ItemTranLine)aBuffer[i];`); an element of a
   `List<dynamic>` converts by itself and needs none. A wrong claim throws InvalidCastException at the cast,
   where Harbour goes on to the first message the object does not answer. A
   parameter named for its class keeps it when a caller passes the parent,
   as a local does, rather than widen to the parent, whatever its slot held
   when that caller came (test138: a slot still untyped, its class in a file
   the scan reaches later, had taken the parent); each such call is an
   `ARG-DOWNCAST` audit row. Any other class still beats a name (`oServer :=
   TCPClient():New()`), and is W0041 against a declaration. Harbour accepts the
   declarations on locals, parameters and statics only, and wants a
   forward declaration (`_HB_CLASS X`) of a class from another file;
   EasiPOS's include/astype.ch removes them for it, as hbclass.ch's
   HB_CLS_NO_DECLARATIONS does, and the generated C is the same (a
   member keeps a plain `AS ARRAY`; an `AS ARRAY OF …` goes whole, so such
   a member may hold NIL). The transpiler never reads that header (includes are
   off), so it sees the declarations as written.
   **`RECORD X( f1, f2 AS … )`, `AS RECORD X` and `AS FIXED ARRAY OF …`**
   (plan C12 / C16, 2026-10-16/17; test155) declare an array used as a
   record: its positions named and typed once, in a line the class parser
   reads like a CLASS (a field by its prefix or by an `AS` of its own, an
   `oX` field by the class its name names). The reftab keeps it as a class
   row flagged `R` whose parameters are the fields, in order. In C# a
   record is a plain sealed class of its fields and a positional
   constructor, nothing else; `AS FIXED ARRAY OF RECORD X` (or `OF
   CHARACTER`, …) is a C# array, `X[]` / `string[]`, and `AS ARRAY OF
   RECORD X` a `List<X>` (test168): a record has no subclasses, so the
   list holds nothing else, and it is a typed list as a `List<string>`
   is (W0041 where a plain array meets it, `ArrayOf<X>( n )` for `Array(
   n )`). A codeblock parameter with an `a` name is the record, or the
   inner list, where the block is handed the elements of such a list
   (AScan(), AEval(), ASort()). A `{ … }`
   literal going into a declared slot — a local's or a static's
   initialiser, an assignment, a RETURN, a declared argument, AAdd()'s
   value — is the record's constructor or `new X[] { … }`, nested as deep
   as the declarations go, and an array literal whose elements are
   literals is laid out one element per line (as a hash of two pairs or
   more is). A subscript that is a constant — a whole-number literal, or a
   `#define` of one, whose value the defines map's fifth column or the
   file's own `#define` line gives (hb_astConstIndex) — on a record is the
   field itself, `aRow[ FLD_LEN ]` → `aRow.iLen`, read or written, typed
   by the scan and checked by C#; `aDef[ FD_FIELD_INFO ]` → `aDef.aFields`.
   W0041 checks a literal by count and field by field, an array's by
   element, a FIXED array against a plain one (a C# array and a List are
   not one) and against AAdd() / ASize() / hb_ADel() / hb_AIns(). W0046 is
   a record read as an array: a subscript that is not a constant or is
   past the last field, Len() and the other array functions given one,
   FOR EACH over one; a row held as `dynamic` is declared before it is
   read. A record or a FIXED array keeps its type into an undeclared slot
   (a C# array or a class is what the value is), and an `a` name takes
   it. Harbour sees arrays: astype.ch removes the RECORD line and the
   declarations whole, a member's `AS ARRAY OF` too, since Harbour
   would refuse such a member NIL where the C# list holds null
   (tests/errors/fixed_record.prg has the warnings). Where a record
   leaves typed code it is still an object: hb_jsonEncode() writes one as
   the array of its fields, as Harbour's is (HbRuntime finds the fields
   by the constructor's parameters; test170), and the audit's LIST-SLOT
   names a record put into an element of a plain array or a hash's
   value, where a reader that subscripts it would throw.
   **`SHAPE X( Key AS …, … )`, `AS SHAPE X` and `AS SHAPE`** (test186)
   declare a hash that is a message: its keys named and typed once, in a
   line read as RECORD's is. A key is the name on the wire, exact in its
   case, and takes its type from its `AS` and nothing else (a key with
   none is W0021). The reftab keeps a shape as a class row flagged `H`
   whose parameters are the keys, in order. In C# it is a sealed class of
   a public field per key, in the declaration's order, on HbRuntime's
   `HbShape`; a key C# keeps as a word is written behind `@`. A
   `{ "Key" => v, … }` literal going into a declared slot (an
   initialiser, an assignment, a RETURN, a declared argument, another
   shape's key) is `new X { Key = v, … }`, one key to a line, each value
   under its key's type, nested as deep as the declarations go; `{ => }`
   is `new X()`, built key by key after. A subscript by a string literal
   is the field, `hcFlags[ "FullScreen" ]` → `hcFlags.FullScreen`, read
   or written, typed by the scan and checked by C#. `AS ARRAY OF SHAPE X`
   is a `List<X>`, `AS HASH OF SHAPE X` a dictionary of them. `AS SHAPE`
   with no name is `HbShape`, which takes any shape and nothing else, and
   `AS ARRAY OF SHAPE` with no name a `List<HbShape>`, a list of shapes of
   several kinds (test188): a literal that goes into one is given to a
   variable of its own shape first, since the list does not say which it
   is. A shape has 160 keys at most, a reftab row's slots; the by-ref and
   nilable bitmaps stay 64 wide, which no routine's parameters pass, and a
   key past the 64th keeps its OPTIONAL on its slot. A key that takes
   anything says so, `Key AS USUAL` (a message's payload; test189): a
   `dynamic` field, where a variable's `AS USUAL` declares nothing its
   prefix does not and a key with no `AS` at all is W0021.
   A shape is a class in C# and a hash only to Harbour, so a shape that
   reaches a hash-named variable through a value of no known type (an
   element of a plain array, an untyped member's value) is converted to
   a dictionary at run time and throws. The scan cannot see it; the
   audit's HASH-ANY lists every hash variable, by name or declaration,
   given such a value, a FOR EACH variable over a plain array among
   them (tests/errors, audit_hash_any.prg).
   The audit's WHOLE-N and its kin list the `n` locals C# keeps decimal;
   one the scan has already made whole (every write a whole number, so a
   `long` in C#) is WHOLE-N-TYPED: the type is right and the name is not
   (tests/errors, audit_whole_n_typed.prg).
   W0041 checks a literal key by key: a key the shape has not, a key that
   is not a string constant, a value of another type (a decimal into a
   whole number), and a key of the shape the literal leaves out, since
   Harbour's hash has the keys its literal names and the class has them
   all; it checks a value put under a key the same way, and refuses a
   plain hash for a shape. W0046 is a string literal subscript the shape
   does not declare. Where a shape leaves typed code it is still a hash:
   HbShape is an IDictionary of the fields by name, so hb_jsonEncode()
   writes it as the object Harbour's hash is, key for key in the declared
   order, and ValType(), Empty(), Len(), the hb_H*() functions and a
   subscript by a variable read it as one; a key cannot be added or
   removed. Harbour sees hashes: astype.ch removes the SHAPE line and the
   declarations (tests/errors/shape.prg has the warnings).
   **`Key AS TYPE OPTIONAL`** (test187) is a key a message may go
   without: a literal may leave it out, and it is there, to hb_HHasKey(),
   Len(), FOR EACH and hb_jsonEncode(), once it has a value, as a key of
   Harbour's hash is there once it is set. The reftab keeps it as the
   key's N. In C# an optional reference (text, a shape, a list, a hash)
   is a field marked `[HbOptionalKey]`, absent while null; an optional
   value (a number, a logical, a date) is a property of the key's type
   over a nullable field `_Key`, so typed code reads and writes the
   plain type, and reading it unset is the bound error Harbour's missing
   key is. NIL for an optional key, in a literal or an assignment, is
   W0041: Harbour would send the null and C# has nothing to send, so the
   key is left out instead. hb_HDel() of an optional key takes its value
   away. A shape built key by key writes its keys in the declared order
   in C# and in the order they were set in Harbour: the same where the
   code sets them in the declared order.
   **`AS HASH OF …`, `AS INTEGER HASH [OF …]`, `AS STRING HASH [OF …]`**
   (2026-10-17; test156) type a hash as the arrays are typed: the keys by
   kind (`INTEGER` whole numbers, `STRING` or nothing strings, what an
   `hn` / `h` name says: the two must agree, W0035), the values by `OF`
   (a scalar, `CLASS X`, `RECORD X`, an array). The transpiler's types are
   HASHC<T> and HASHN<T>, and C# gets `OrderedDictionary<string|long, T>`
   with the values typed in storage, so a `{ k => v }` literal under the
   declaration is that dictionary with each value under the value type (a
   record's constructor), `hb_HSet( h, k, { … } )` the same, `h[ k ]` is a
   T (`h[ k ][ FLD_LEN ]` the record's field), and FOR EACH over the hash
   types the loop variable. A typed hash is its own C# type: a plain hash
   into it, or it into a holder of dynamic values, is W0041, and the slot
   of an `h` parameter given a typed hash by its callers takes the type
   (hb_refTabAddFunc keeps a refined family type over the prefix's weak
   one, for FIXED arrays too). A bare `AS HASH` stays what it was, keys
   by use. Harbour sees `AS HASH` (astype.ch).
3. **Initialisers and defines**: a `#define` with an integer value is
   integer tier (the defines map), and a LOCAL or STATIC initialised
   from an integer literal, such a define, or another integer variable
   becomes an INTEGER *candidate*. One initialised as INTEGER outright —
   from such a define, a call returning `long` (`hb_bitAnd`, a routine
   returning an `i` local), an `AS INTEGER` member — goes back to
   `decimal` if it later takes a fraction (a division, a fractional
   literal), where every write into a `long` would otherwise be cast and
   the fraction dropped (test121). An `i` name never does: W0024 names
   the site instead. A USUAL initialiser — a call whose RETURNs disagree,
   as flags.prg's TypedFlag() returns GetFlag()'s value — is no evidence
   against a name that commits to a type: `local lValue := TypedFlag(…)`
   stays LOGICAL, as its C# declaration `bool` does, and so does a RETURN
   of it (test129).
4. **Pass 2.5, per function**: the candidate stays `long` only if every
   write to it is provably integral (integer literals, defines, `+ - *
   %` of integrals, `++`) and it is used as an index or feeds an
   integer member. A fractional literal, a division result, `/=` or
   `^=` disqualify it — W0026 at that site if it was index-used.
   Parameters are never retyped this way; their type is the reftab
   slot. A **file STATIC** takes its type from its initialiser and is
   demoted only by a hard disqualifier in any function of the file (a
   division or a fraction written into it); a soft write leaves it
   `long`, and the assignment coerces (test98).
5. **Across files, the reftab**: a parameter slot refines from what
   callers pass (OBJECT to a class, USUAL to a concrete type, two
   classes to their common ancestor); integer callers never narrow a
   NUMERIC slot; a real conflict widens to USUAL with a W0022. Return
   types come from the RETURN expressions, member types from their
   declarations, and a `Class():New(…)` call site refines the
   constructor's own slots (test93). A send passes on its method's return
   type as a call does its function's — the method's own row,
   `Class::Class__Method`, up the receiver's parents (test132); the
   inference used to read a send's member rows only. A call to one of the file's STATIC
   functions reads that function's own row, `<file>::<Name>`: the file's
   function list decides it, not the key's text, since member rows share
   the separator and a class may be named after its file (OrmTestSuite in
   ormtestsuite.prg). Before that, `oFirst := SharedIdsFixtureTable()`
   stayed dynamic, only the typed callers refined OrmTestOrderedIds()'s
   slot, and the call passing the fixture failed in the binder (test129).
   That rule stands (Alex, 2026-09-29): an untyped caller has no say in a
   slot's class, and C# converts its value at the call, which throws if it
   holds another class. Each such call is an `ARG-DYNAMIC` audit row, for
   review rather than a gate: most pass the right object untyped (a table
   out of `hORMTables`), some rely on a guard the scan cannot see
   (`aBuffer[i]` after `aBuffer[i]:nType == ITEM`). A call passing a parent
   into a parameter named or declared one of its subclasses is a downcast:
   the slot keeps its class, the call casts, and the call is an
   `ARG-DOWNCAST` row.
   The scan and the emitter infer a body from the same start: its
   parameters seeded with their slot types — an OBJECT slot, which no
   caller refined, with the class its name gives (`oTransaction`) — and,
   in a method, the class Self is. The emitter used to start with none,
   and typed a return from an assignment (`nClkPanel := PanelDefault(…)`,
   a `long` into a `decimal` parameter) where the scan had recorded
   NUMERIC.
6. Anything still unknown is `dynamic`.

Day to day: the prefix is the contract, `AS INTEGER` promises "never a
fraction" so anything fractional flowing into one needs `Int()` or
`Round()` at the feed, and a define'd constant makes a static integer.

### Where to look when you lose track

- **The generated `.cs`** is the ground truth: the declaration says
  `long` or `decimal`, and a cast or `HbDiscard` shim at a call site
  says what the emitter had to reconcile.
- **`reftab.tab`**: one row per function, method and typed member —
  `SetCurrentPanel - - 1 nPanel:NUMERIC:-` is the slot the callers
  agreed on; `Transaction::nTtlCovers - INTEGER 0` is the declared
  member. `Class::Class__m` rows are methods, `Class::member` rows are
  members and properties; flags on a slot are `R` by-ref, `N` nilable,
  `W` reassigned, `C` conflict, `D` declared default.
- **The type audit** (`notes/type-audit.tsv` in easipos-transpiled):
  ORM-NARROW and INT-CONFLICT rows are exactly "a decimal feeds an
  integer", per site; MEMBER-TYPE rows say what evidence a member's
  type rests on; ARG-DYNAMIC rows are the calls that pass an untyped
  value into a class-typed parameter, converted (or refused) at run
  time (`Self` counts as its method's class and `@var` as the variable's
  type, as C# binds them), and ARG-DOWNCAST rows the calls that pass a parent into a
  parameter of its subclass, cast at the call. WHOLE-IN-DECIMAL rows
  (2026-10-19) are a def field declared with decimals meeting a whole
  number: written from an INTEGER member, local or call (or `f := f + i`),
  read into one, or returned by a routine declared AS INTEGER, the field's
  DBF name, length and decimals read from fieldtypes.tsv's columns 4 to 6
  (hb_fieldTypesMemberShape()); a literal does not count, every total
  being reset with 0, nor does an `x` name, which holds anything on
  purpose. It is the list for EasiPOS's batched def migration
  (its plan E21); its first run also found a 2023 slip, the forex
  subtotal writing the rate into the free key's quantity. It is a
  leaderboard, not a gate. ORM-WIDEN rows are ORM-NARROW's mirror: a
  whole-number field (a numeric row with no decimals, `long` in C#,
  `oPLUTable:nNo`) read into an `n` local that stays decimal and is given
  only whole numbers, never passed by `@`, or passed to an `n` parameter
  the reftab types NUMERIC; they are scripts/rename_locals.py's worklist.
  Pass 5 (hb_astRefineBlock()) finds them, after Pass 2.5 has made the
  locals it can `long`. The same pass records every write to a field
  declared with decimals as DEC-FIELD-WRITE, with what it writes (whole,
  constant, number, fraction, unknown); audit.py moves those rows out of
  the leaderboard into notes/decimal-fields.tsv, a verdict per field: a
  field the POS writes only whole numbers into is a candidate for N n,0.
  The pass also notes what every `n` variable is given (hb_astWidenWrite()):
  WHOLE-N rows are `n` locals every write to which is a whole number,
  never passed by `@`, a FOR EACH or RECOVER USING variable, `i` names to
  be; WHOLE-N-BLOCKED rows are locals given a whole number but one value
  the scan cannot prove, that value the source fix. A literal counts as
  whole; a write the scan cannot prove, or one that may hold a fraction,
  keeps the local `n`. Parameters need every call: the census rows N-PARAM
  (what the body writes into it), N-ARG (what each call passes) and
  N-DYNSEND (a send through an untyped receiver, which may reach any
  method of that name) are joined by audit.py into notes/whole-params.tsv
  and a WHOLE-N-PARAM row per parameter every call passes a whole number;
  notes/n-locals.tsv lists every `n` local with its first unproven value.
  A file's STATICs are left out, other routines writing them.
  The pass notes, too, what is put into every undeclared `a` local
  (hb_astListElem(), hb_astListWhole()): an element (`a[ i ] := x`,
  AAdd(), hb_AIns(), AFill(), a literal's) or the whole array, which says
  something only when it is a literal or its element type is known. Each
  value is of one kind (strings, whole numbers, numbers, arrays, hashes,
  logicals, dates, a class with its subclasses, a record, another type).
  LIST-STRING, LIST-CLASS and LIST-INTEGER rows are locals every element of
  which is a string, an object of one class or its subclasses, or a whole
  number (INTEGER, or a literal with no fraction): typed lists, or arrays
  of whole numbers, to be (plan C12): an `ac`, `ai` name. LIST-BLOCKED rows
  hold one of those kinds and one value the scan cannot prove, that value
  the source fix. LIST-ESCAPES rows hold strings or whole numbers and are
  themselves put where C# holds them as `dynamic` (an array literal, a
  hash, another array, an element, member or parameter of no known type):
  as a typed list they would be read back as a plain array there and
  throw, so what they go into is typed first. LIST-SLOT rows are a typed
  list already, put into an element of a plain array or a hash's value,
  which throws where a reader takes it back as a plain array: each reader
  is checked, or the container typed;
  `{}`, NIL and ASize()'s
  padding say nothing, and Array( n ), `LOCAL a[ n ]`, `@`, a FOR EACH and
  a RECOVER USING variable block. The census rows A-LOCAL become
  notes/a-locals.tsv, every undeclared `a` local with what it holds.
  EXACT-BLANKS rows are string comparisons that SET EXACT can decide
  differently: EasiPOS runs with SET EXACT ON, under which Harbour's `!=`,
  `<>`, `<`, `<=`, `>`, `>=` and AScan() ignore the trailing blanks the
  longer string has past the shorter one, where the C# compares exactly
  (`==` is exact in both). Each operand is trimmed (a literal with no
  trailing blank, AllTrim(), RTrim(), Trim(), hb_ntos(), Str(), StrZero(),
  DToS(), Time(), ValType(), Type(), Upper() or Lower() of a trimmed one,
  an ORM field, which the ORM AllTrim()s as it reads, EasiPOS's
  GetFlagC(), which returns its text right-trimmed, a part of a value
  with no blank in it at all (`Left( Time(), 5 )`: Time(), DToS(),
  StrZero(), hb_ntos(), ValType(), a literal without one, and such
  values joined), two trimmed values joined, an IIF() of two trimmed
  ones, or a LOCAL every assignment of which is trimmed (the observe
  walk notes what each LOCAL is given; one passed by `@` or added to
  with `+=` is unknown, as a parameter and a static are)), padded
  (PadR(), PadC(), Space(), a literal ending in a blank) or unknown; a
  comparison with a side that is not trimmed is a row, its detail
  starting with the worse kind. A test for NIL is no row, nor is AScan()
  with a block or hb_AScan()'s lExact .T.; the fix is `!Empty( x )` for
  `x != ""`, `!( a == b )` where two codes or names are meant to differ
  exactly, RTrim() on the side that may carry blanks where an order is
  compared.
- **The scan log**: W0026 names the site that demoted an index-used
  variable, W0022 the caller that conflicted with the others, W0024 a
  name whose prefix disagrees with what it holds.

---

## C# emission features

| Harbour                          | C#                                                       |
|----------------------------------|------------------------------------------------------------|
| `LOCAL x AS NUMERIC`             | `decimal x`                                               |
| `LOCAL x := 5`                   | `decimal x = 5;`                                         |
| `LOCAL x`, no initialiser        | `decimal x;` where C# sees an assignment before every read, `decimal x = 0;` (NIL) where a read may come first, the type's default written out (`0`, `false`, `null`; a date's `default`, HbRuntime's empty date; hb_csDefaultValue): the emitter walks the routine as C#'s definite-assignment rules do, branches met, loops, SWITCH and SEQUENCE leaving the state they found, `@x` a read, a codeblock reading where it is created; anything it does not model keeps the default (hb_csDaNeedsDefault, test159) |
| `LOCAL a := { "x" }`, `LOCAL o := X():New()` | `var a = new List<dynamic> { "x" };`, `var o = new X();` — a local whose initialiser is one `new` of its declared type, nothing before or after it, is `var`, since C# infers that type. A cast, a call on the new object (`decimal n = new X().Count();`), a function's result and a `new` of another type keep the type written out. The emitter writes the initialiser to a scratch file beside the output and reads it back to tell (hb_csCaptureExpr, hb_csInitIsNewOf; test160) |
| `LOCAL c` used in one block      | declared in the innermost block that holds all its uses, just before the first, as a C# author declares it (hb_csScopeAnalyse, test161). A loop's body is a new C# scope on every pass where Harbour's variable keeps its value, so a LOCAL goes into a loop only when nothing carries from one pass to the next (C# sees it assigned before every read there, or its declaration is its first assignment) and no codeblock uses it, which would capture a variable of its own on each pass. Its initialiser is none or a constant (a literal, an array or hash of them): one that calls or reads something stays at the top, where Harbour runs it. Where the first statement assigns it, the value not reading it, the two are one statement, `string cName = GetName();` (`var` for a `new` of its type), at the routine's own level too: the statement's C# is captured and joined only when it is that one assignment (hb_csEmitJoined). A routine with anything the walk does not model (a macro, an alias given by an expression, a C# block) keeps every declaration at the top; `MEMVAR->x` and `FIELD->x` name no LOCAL |
| `:=` / `==` / `=`                | `=` / `==` / `==` (assignment vs equality)               |
| `.T.` / `.F.` / `NIL`            | `true` / `false` / `null`                                |
| `"€/kg"`, `"Signaturzähler"` — a string literal | `"€/kg"`, `"Signaturzähler"` — a Harbour string is bytes and the program's code page is UTF8EX, so a literal's UTF-8 is text and is written as that text; a transpiled string is text, a char to a character (HbRuntime.Bytes.cs). A byte that is not UTF-8 (a source still in Windows-1252, a printer's control byte) is the char HbRuntime carries a byte in, `\uF780` to `\uF7FF`, and is written back as that byte. EasiPOS compiles with `-ku`, so `Chr()`, `Len()`, `Asc()` and `At()` of constants mean what they do at run time (`Chr( 250 )` is the character); `hb_BChar()` of a constant is a byte, and constant bytes whose pieces spell a character together (`hb_BChar( 0xEF ) + hb_BChar( 0xBB ) + hb_BChar( 0xBF )`) are written as one literal. Strings order by UTF8EX's sort table (HbRuntime's StrCmp(), tools/genunisort.py). String `#define`s alike (gendefines.py; `hb_BChar( n )` as `chr( n )`). test147 |
| `.AND.` / `.OR.` / `.NOT.`       | `&&` / `\|\|` / `!`                                      |
| `^` / `$`                        | `Pow()` (decimal) / `HbIn()` (substring or hash-key) |
| `IIF(c, a, b)` in expression pos | `(c ? a : b)`                                            |
| `iif(c, a(), b())` as statement  | `if (c) a(); else b();` (empty branches → `default`)     |
| `AAdd(a, x)`, `ASize(a, n)`, `hb_ADel(a, n, .T.)`, `hb_AIns(a, n, x, .T.)` | `AAdd(a, x)` … — the array is a `List<dynamic>` (a typed list a `List<string>`) and the functions change it in place, so every holder sees the new length: a second variable, an element of another array (`AAdd(aX[i], y)`), a member. No `ref` (C# arrays took one, and an array held anywhere but the variable passed kept its length; test112, test125) |
| `SWITCH x` / `CASE a` / `CASE b` … `EXIT` | `switch (x)` — Harbour runs from the matching CASE on until an EXIT: a CASE with no statements stacks its label on the next (`case a: case b:`), a body that runs on ends in `goto case <next>;` or `goto default;`, one that EXITs in `break;` (every CASE had ended in `break;`, so a stacked label did nothing; test126) |
| `FOR i := 1 TO n STEP k`         | `for (i = 1; i <= n; i += k)`, `for (long i = 1; …)` when nothing outside the loop uses the counter and its start does not read it (test161) — `>=` for a negative constant step; a step that is not a constant is `ForTest(i, n, k)`, its sign tested on every pass as HB_P_FORTEST does (test111) |
| `FOR EACH cLine IN aLines`       | `foreach (string cLine in HbEnumValues(aLines))` where nothing outside the loop uses the variable and the body does not assign it, `foreach (string __hb_fe_cLine in …) { string cLine = __hb_fe_cLine; … }` where it does (test161). Otherwise Harbour's loop variable is a local of the routine, and a C# foreach cannot loop on one, so it runs on a temporary of the local's type and assigns the local, `cLine = __hb_fe_cLine;` (test135). An integer local's temporary is `long`, so each element is cast as a decimal written into an `i` name is anywhere (Alex, 2026-09-29). Two differences are scan warnings, fixed in source: Harbour restores the variable when the loop ends, where C# keeps the last element (W0038 on a read after the loop), and a variable integer by inference only drops a fraction Harbour keeps (W0039) |
| `{\|a, b\| expr}`                | `((Func<dynamic, dynamic, dynamic>)((a, b) => expr))` — a parameter is typed by its Hungarian name (`{\|cName\| …}` a `string`, `oPLUTable` its model), or, when its name says nothing, by the element type of the declared array an AScan / AEval / ASort hands it (`{\|x\| x:nType == ITEM}` over an `AS ARRAY OF CLASS TranLine` is `Func<TranLine, bool>`; not a value type, which would make a NIL element a zero); the result by the body where it is certain (a comparison or logical operator `bool`, a statically typed scalar its type; an array element stays `dynamic`). A local initialised with a block is declared with the same signature. HbRuntime calls a block through a compiled delegate and converts a number to a `decimal` or `long` parameter first, which a C# call would not; NIL to a value-typed parameter is its zero (test141) |
| `{\|x\| Proc(x)}`, `Proc` a PROCEDURE | `((x) => { Proc(x); return null; })` — a PROCEDURE is `void`, and Harbour's block yields NIL: written `=> Proc(x)` it compiled only while an argument was `dynamic` (the call bound at run time) and then failed, void having no value (EasiPOS's XZFirst(), rwparse's RWLine() loops). The scan records a PROCEDURE in the reftab (flag `N`), a method declared one too, so a call into another file is known; the block's result stays `dynamic`. A last expression of several alike (test145) |
| `{\|x\| f(x), n := 0, x > 1}`    | `((x) => { f(x); n = 0; return x > 1; })` — every expression runs, the last is the value; a middle one that is not a call, assignment or step is `_ = …;`, an IIF is if/else (test110) |
| `X():New(a)` where X's chain declares `Init` and no `New` | `Initialised(new X(), self => self.Init(a))` — Harbour's `New()` runs `Init()` and answers the object whatever `Init()` returned (a `(X)new X().Init(a)` answered NIL for easipos's Transaction and POSStatus); `X():Init(a)` is `new X().Init(a)` and answers `Init()`'s result (test124). With or without arguments, any message but `New` is sent to the new instance and answers its own result: `X():Init()` is `new X().Init()`, `X():Initialise()` is `new X().Initialise()` (test144) |
| `Self` / `::`                    | `this`; a member bare (`nCount`), `this.nCount` only where a parameter, local, codeblock parameter, PUBLIC or MEMVAR of the same name needs it (Alex; in INLINE bodies too, where any free use of the name keeps it) — `Class.var` for a `CLASS VAR`; `((dynamic)this).m` for a member neither the class nor an ancestor declares — an ancestor in another file included, read from the reftab (test131; TestSuite's oTestAssert had gone through the DLR 505 times in ormtestsuite.cs) — which on a dynamic class reaches its bag; `this.Super()` and the other built-in object messages keep `this.` (extension methods need a receiver) |
| `PUBLIC oX := X():New()`         | `public static X oX;` on the owner's Program partial, `oX = new X();` at the statement: a PUBLIC whose name names a class is that class (plan C13's `oHWFlags`, 2026-10-18; test157), as a local so named is, and every file's reads of its members are static. A sized `PUBLIC a[n]` is `List<dynamic>`, any other PUBLIC `dynamic`: its value is whatever its writers put there, and only the name is evidence |
| `::&( cName )`, `o:&( cName )`   | `GETMEMBER(o, cName)`, `SETMEMBER` for an assignment, `SENDMSG` for a call (test42). A class that sends one to Self is a *dynamic class* (reftab `D`), extending `HbDynamicObject` when it has no parent, so an instance may hold members no declaration names (SQLtTable's bag). It is still its own C# type (test134): a receiver of it has its declared members and methods checked when C# builds, and only a member no class in its chain declares goes through `((dynamic)o).m`, which reaches the bag (it was `dynamic` everywhere until 2026-09-29). A macro send to another object (BrowseDialog's `::oOrmTable:&( cField )`) says nothing of the sender's class |
| `METHOD M() AS <type> INLINE expr` | `public <type> M() => expr;` — the declared return is the method's and its reftab row's, so callers type (Dialog's `ExitCode() AS INTEGER`, SQLtTable's `Found() AS LOGICAL`); an INLINE method without one stays `dynamic`, its body being text the emitter translates, not an expression the typer reads. Its parameters are typed by their names, as a method's are, in the C# and in its reftab row (`cCondition` a string, `xDefault` dynamic; test191) |
| `VAR x READONLY`                 | `{ get; protected set; }`: read by anyone, assigned by the class hierarchy, as Harbour's READONLY lets the class's own methods assign it (`{ get; }` took a constructor only). A non-public READONLY member is `{ get; set; }`, since C# rejects an accessor repeating its property's accessibility (CS0273); test122 |
| `CLASS X ... MODULE FRIENDLY`    | the file's functions reach the class's non-exported members, as Harbour's friend rule has it: PROTECTED is `protected internal`, HIDDEN `internal`, a public READONLY's setter `protected internal` (ormsql.prg's PreparedSeek() reads SQLtTable's hSeekStmts); test122 |
| `DESTRUCTOR Release`             | the method, plus a finalizer `~X() => RunDestructor(() => Release())`: it runs when the collector reclaims the object, and `hb_gcAll()` waits for finalizers, as Harbour's runs destructors before it returns — twice, since an object waiting for its finalizer keeps what it references alive through that collection (a table's hbsqlit3 connection, whose handle closes the file, goes in the second). Harbour also runs one the moment the last reference goes; unoptimised C# (a Debug build, and in a Release build every method's first, tier-0 compile) keeps a routine's references alive until it returns, so `o := NIL; hb_gcAll()` frees nothing inside the same routine. A Release build with `<TieredCompilationQuickJit>false</TieredCompilationQuickJit>` compiles every method optimised from its first call, so a dropped object can be collected at once, members and locals alike: EasiPOS ships that way, and its `AddOpenORMTable()` collects before it refuses an exclusive open. Optimised code inlines small methods, whose frames then leave a stack trace and `ProcName()`'s count. The same goes for anything released by dropping it, an hbsqlit3 connection above all (hbsqlit3 has no `sqlite3_close()`): code that needs it gone lets it go in a routine it calls, and collects after that returns (easipos ormtestsuite.prg's `OpenAndDropTestTable()`, `RunSharedIdsExternalChange()`), or closes explicitly (`SQLtTable:Close()`). RunDestructor reports an error rather than let it end the process; test122 |
| `METHOD COMMIT() CLASS X` under a declared `METHOD Commit()` | the declaration's spelling, for the definition (`hb_csDeclaredMethodName`) and for every send in any file (the scan's reftab row, `hb_refTabDeclaredMethod`): Harbour pairs them in any case, C# names are exact; test122 |
| `ClassName():New()`              | `new ClassName()` — or `(ClassName)new ClassName().New()` when the class declares a `New` / `Init` body (it used to be skipped). A name the reftab does not know as a class (`hbClass()`, `TOleAuto()`) leaves the receiving local `dynamic` (test103) |
| `ClassName():New(args)` / `:new(args)` | `(ClassName) new ClassName().New(args)` (method name uppercase-normalised — `new` is a C# reserved word) |
| `BREAK [x]` / `Break( x )`       | `throw new HbBreak(x)` — the value goes to RECOVER USING, NIL for a bare BREAK (test114) |
| `QUIT`                           | `__Quit()` — `throw new HbQuit()` under `RunEntry`: it unwinds the thread (ALWAYS runs, no sequence takes it, a `WITH` catch included) and ends it, the program when it is the main thread (test115) |
| `THREAD STATIC x`                | `[ThreadStatic] public static … x` — one per thread; an initializer other than NIL, 0 or .F. is W0034 (test115) |
| `@Func()`                        | `FuncPtr(nameof(Func))` for a function the program defines, in its declared spelling (`nameof(<FileBase>_Func)` for a STATIC function of the file, test115), so the C# compiler refuses a reference to a function that is not there; `FuncPtr(typeof(HbRuntime), nameof(HbRuntime.Upper))` for one of the runtime and `FuncPtr(typeof(HbSqlit3), nameof(HbSqlit3.sqlite3_bind_text))` for a library's, which FuncPtr() by a name alone, looking in the program, never found (test179) |
| `BEGIN SEQUENCE … RECOVER USING v … END` | `try { … } catch (HbBreak b) { v = b.Value; … }` — only a BREAK: a runtime error goes on to the error block at the entry point (`HbRuntime.RunEntry`), as in Harbour. An `x`-named or unprefixed `v` is `dynamic` whatever its initializer (test114) |
| `BEGIN SEQUENCE WITH {\|e\| break(e)} … RECOVER USING v` | `catch (Exception ex) { v = HbError.From(ex); … }` — every exception, `v` the Error object Harbour would raise (or an explicit BREAK's value); `{\|\| break()}` gives NIL. Any other error block is E0101 |
| `BEGIN SEQUENCE … END` (no RECOVER) | `catch (HbBreak) { }` — the BREAK ends at END; with ALWAYS and no RECOVER a `finally` alone, the BREAK going on outward (HB_P_ALWAYSEND). `WITH` and no RECOVER swallows every error, a W-level warning |
| `{ => }` empty hash, `{}` empty array | `new OrderedDictionary<string, dynamic>()`, `new List<dynamic>()`; a FIXED array's `System.Array.Empty<T>()` (test160) |
| `ACCESS` / `ASSIGN`              | C# property `{ get; set; }`                               |
| `Foo(@x)` + `PROCEDURE Foo(x)`   | `Foo(ref x)` + `Foo(ref decimal x)` (type from refTab)   |
| `Fred(x)` short call             | `Fred(x)` (relies on `= default` on declaration)         |
| `Fred(x, , z)` middle gap        | `Fred(x, nC: z)` (named argument syntax; `Class():New(a, , c)` and `::Super:New(a, , c)` resolve the row through the INHERIT chain — a gap nothing can name passes `null`) |
| `::Super:M(oDyn)`, `oDyn` dynamic-typed | `base.M((object)oDyn)` — cast to the parent slot's type (`object` for a dynamic slot) so the statically-bound base call compiles (CS1971) |
| `Foo(a, b, extra)` against `PROCEDURE Foo(a, b)` | `Foo(a, b)` — the extras are dropped as Harbour drops them at run time; the scan's W0018 is what stops the pipeline (test104) |
| `PCount()` / `hb_AParams()` in a function that reads them | `hbva.Length` / `hbva` — the signature widens to `params dynamic[] hbva` and the named parameters are re-bound from it, file-static functions included (test102) |
| `d1 - d2`, `d + n`, `n + d`, `d - n`, `d += n` on DATE operands | `(decimal)(d1.DayNumber - d2.DayNumber)` (decimal, so a later `/` stays float), `d.AddDays((int)(n))`, `d = d.AddDays(...)` — `DateOnly` has no operators; TIMESTAMP is left alone (test101) |
| `x1 < x2` (`<=`, `>`, `>=`), both operands untyped | `Cmp(x1, x2) < 0` — an `x` name, an element of a plain array, a function that answers any type, a block's or a function pointer's result, against another such or an operand of no known type: either may hold a string when the line runs, and C# has no ordering operator for two strings, through `dynamic` either. `HbRuntime.Cmp()` orders two strings as StrCmp does and two logicals .F. first, and leaves numbers, dates and what cannot be ordered (Harbour's argument error) to the runtime binder. An operand the emitter merely cannot name (a record's member, a `#define`) keeps the operator (test183) |
| `c1 < c2` (`<=`, `>`, `>=`) on string operands | `StrCmp(c1, c2) < 0` — a concatenation counts as a string when its parts do, an IIF when both branches do (buffcons.prg's sort key ends `+ iif( l, "1", "0" )`); an exact, ordinal comparison; Harbour's SET EXACT OFF rule (a longer LEFT operand with an equal prefix is EQUAL) is deliberately not reproduced (Alex, 2026-09-19); `==` stays `==`, and `=` is refused (E0100) (test101) |
| `METHOD ToString()`              | `public override string ToString()` — it is object.ToString (test103) |
| `METHOD M(...)` in a class, and a subclass that redeclares it | `public virtual ... M(...)` on every class method; `public override ... M(...)` when the nearest ancestor declaring `M` has the identical signature — arity, varargs spread, per-slot ref / nilable / type and return type. Harbour dispatches on the receiver's own class, so a hide would call the base method through a base-typed reference (CS0108, the test suites' parameterless `New()`); a redeclaration with different parameters is an overload and gets neither (test49's `Speak()`) |
| `TOleAuto():New("ADODB.Recordset")` | `Xhb.TOleAuto().New("ADODB.Recordset")` — xhb's class function is a static factory; `New` creates the COM object through `Type.GetTypeFromProgID` |
| `wapi_Sleep(n)`, `sqlite3_bind_int64(p, 1, n)` — a contrib library's function | `HbWin.wapi_Sleep(n)`, `HbSqlit3.sqlite3_bind_int64(p, 1, n)` — routed to the library's class, never HbRuntime (test106, [Contrib libraries](#contrib-libraries)) — unless the program defines the name itself: then, as Harbour's linker has it, the call is to the program's own function (EasiPOS's `FT_Elapsed`, `FileSize`, `Random`; test108) |
| Function-final `RETURN` no path reaches | omitted — Harbour's level-1 warning forces it to exist; C# would report CS0162 |
| `IF nB != NIL`                   | `if (nB != null)` with `nB` emitted as `decimal?`        |
| `DEFAULT lX TO .T.` / `hb_default(@nX, 40)` on a value slot | `bool lX = true` / `decimal nX = 40` on the declaration; the guard is dropped (see [NIL semantics](#nil-semantics)) |
| `DEFAULT nIdx TO <expr>` on a value slot (or any declared default at/before a `ref`) | `decimal? nIdx = null` at the boundary, `decimal nIdx_ = nIdx ?? <expr>;` where the guard stood, later references aliased to `nIdx_`; callers pad `default(decimal?)` into a pre-ref gap |
| `VAR bFilter AS CODEBLOCK INIT { \|\| .T. }` | `private dynamic bFilter = ((Func<dynamic>)(() => true));` — the codeblock is parsed, not passed through as text |
| Array index `a[i]`               | `a[I(i)]`, `a[I(19)]`: HbRuntime's `I()` answers the List's 0-based `int` and throws on an index below 1 or with a fraction, so the Harbour index stays readable and its errors are Harbour's (test151; the same in an INLINE body, test123). A loop's `i` does not hide it (C# compares case); a local or member spelt `I` makes it `HbRuntime.I` |
| `a / b` with both operands C#-integral | `(decimal)(a) / b` — Harbour `/` is always float (`7/2 == 3.5`); the cast is emitted only when both sides are statically `long` (int literals, INTEGER locals, int/long defines, ORM int fields, `AS INTEGER` members). `%` needs no cast; `^` already routes via `HbRuntime.Pow`. See [test84.prg](tests/test84.prg) |
| `oX.nIntMember := <decimal expr>` | `oX.nIntMember = (long)(expr);` — writes into `AS INTEGER` members and int/long ORM fields are coerced; the truncation is recorded in the audit (`ORM-NARROW`). The receiver may itself be a member (`::oTestOrmTable:nTestNo`, `oPOSStatus:oFree:nFixedNo`): its class comes from the receiver probe, and an undeclared `VAR oX` is read as the class its name names, as it is declared. A receiver C# holds as `dynamic` needs the cast most: the runtime binder has no implicit decimal → long either, so the write threw. See [test140.prg](tests/test140.prg) |
| `RETURN <decimal expr>` in a routine declared `AS INTEGER` | `return (long)(expr);` — the declared return takes the cast an `i` local's initialiser does (`RETURN Len( ::aBuffer )`, a `%` result); an IIF is as integral as its two branches, so a bit setter's `IIF( lx, hb_bitOr(…), hb_bitAnd(…) )` stays uncast (test119, test121) |
| Hash subscript `h["k"]`          | `h["k"]` (string keys passed through)                    |
| `? expr`                         | `QOut(expr)`                                   |
| `Str(n)`, `Len(s)`, `Upper(s)`…  | `Str(n)`, etc., HbRuntime's *(via `hbfuncs.tab`; `HbRuntime.Str(n)` where a nearer name would take it)* |
| Comments (`*`, `&&`, `NOTE`)     | `// …`                                                    |
| `#define NAME val`               | `const T NAME = val;` inside `Program` class             |
| `#include`                       | nothing: a header's constants arrive as `<Header>Const.NAME` (the defines map), its classes through the reftab |
| `HB_SYMBOL_UNUSED(x)` / bare-value stmt | *(no emit — CS0201 / E0020 avoided; see [test72.prg](tests/test72.prg))* |
| `#pragma BEGINCSHARP` … `#pragma ENDCSHARP` | a type declaration: the block, verbatim, at namespace level (test105); inside a routine, anything else: C# statements where the block stands, re-indented (test107) — see [Embedding C#](#embedding-c--pragma-begincsharp) |

### Strong typing strategy

Parameter types come from two sources, with the table winning when
available:

1. **`hbreftab.tab`** — refined type from call-site analysis. This
   is what you get for any parameter that's called with a
   strongly-typed argument somewhere in the codebase.
2. **Hungarian inference** — fallback for parameters the table has
   nothing useful for (yet).

Function declarations get `= default` on every parameter slot after
the last by-reference parameter so callers can omit trailing args.
Reference parameters can't carry defaults (C# rule), which is why the
"after the last ref" position is the cutoff. Nilable parameters get
`= null` instead of `= default`.

Standalone functions emit into a `public static partial class Program`
so multi-file projects (e.g. test19, test20) can have their separate
`Program` definitions merged into one class at the C# build step.
Single-file projects are unaffected.

Operands have a static type too, not only declarations. The emitter's
`hb_csExprCsType` reads back the C# type an expression will have in
the emitted code — a local or parameter's declared type, a DATA
member of the class being emitted, a def-class field through the
fieldtypes map, any other member through its reftab row up the
INHERIT chain, a call through its reftab return type and then
`hbfuncs.tab` — and answers NULL for anything dynamic. The operator
rewrites C# forces (`DateOnly` arithmetic, string ordering) consult
it; when it says NULL the operator emits as written, which for a
dynamic operand is what the DLR wants.

### Parameters — one Harbour mechanism, many C# ones

Harbour has a single parameter mechanism: every parameter is untyped
and by value, a caller writes `@` to pass by reference, any argument
may be omitted (the slot is `NIL`) and any extra is ignored. C# has
none of that, so the emitter reconstructs it, one piece at a time,
from the reftab's per-slot flags — `R` by-ref, `N` nilable, `C`
conflict, `W` reassigned, `D` declared default — and the row's `V`
(variadic) flag. This is the inventory; the deeper sections it points
to hold the reasoning.

**On the declaration**

| Harbour                                  | C# mirror                                                                 |
|------------------------------------------|---------------------------------------------------------------------------|
| untyped parameter                        | the type refined from call sites, else the Hungarian prefix; `dynamic` when unresolved or when call sites disagree (`C`). A caller's INTEGER never narrows a callee — widened to NUMERIC at the door |
| trailing arguments omitted               | `= default` on every slot after the last `ref` — C# forbids defaults on `ref` slots, hence the cutoff ([Strong typing strategy](#strong-typing-strategy)) |
| body tests the parameter against NIL     | `T?` with `= null` (`N`); refused on `n`/`l`/`d`/`t` names, whose prefix is the contract ([NIL semantics](#nil-semantics), test18, test53) |
| `DEFAULT p TO v` / `hb_default(@p, v)`   | a constant after the last `ref` becomes the C# default and the dead guard goes; an expression, or a slot at/before a `ref`, goes nullable at the boundary with a normalising local where the guard stood (`D`; test87, test88) |
| some caller writes `@p`                  | `ref T` for every caller (`R`). A by-ref ARRAY slot the callee never reassigns (no `W`) is elided to a plain `List<dynamic>` — element writes and length changes propagate anyway |
| `Foo(...)`, `PCount()`, `hb_AParams()`, a name defined twice with different counts | `params dynamic[] hbva` (`V`), the named parameters re-bound from the array (test102) |
| callers that stop before the first `@` slot | the **short overload**, below |

**At the call**

| Harbour                                  | C# mirror                                                                 |
|------------------------------------------|---------------------------------------------------------------------------|
| trailing gap `Foo(a)`                    | dropped — the declaration's `= default` takes it                          |
| middle gap after the last `ref`          | named arguments: `Foo(a, nC: c)` (test90)                                 |
| arguments that stop before the first `ref` | emitted as written, so the call binds the **short overload** (an inner gap `default(T?)`; test150) |
| gap at or before a `ref`, an argument at or past it | padded: `default(T)`, `default(T?)` where the callee declares a default (`D`), `ref HbDiscard<T>.Value` for a `ref` slot |
| more arguments than declared             | the extras are dropped, as Harbour drops them; W0018 at scan is what stops the pipeline (test104) |
| `@x` at a `ref` slot                     | `ref x` when `x` is a storage location of the slot's type; otherwise a typed temp, passed by `ref`, written back — the ref shim ([Non-`@` call sites](#non--call-sites-at-by-ref-parameters), test71, test91) |
| plain `x` at a `ref` slot                | `ref HbDiscard<T>.Seed(x)` — the callee sees the value, the write goes nowhere, below |
| a dynamic argument in `::Super:M(…)`     | cast to the parent slot's type (test92)                                   |
| `Foo(...)` spread                        | the caller's `hbva` passed through                                        |
| `Class():New(a, , c)`                    | the row resolved through the INHERIT chain; a gap nothing can name passes `null` (test90) |
| `x:M(a, , c)` on a receiver of unknown class | named when every class declaring M gives it the same parameter names — the gap takes the declared default, where `null` failed a `decimal` or `bool` slot in the binder (easipos TestEval; test128) |
| a call whose name a local shadows        | qualified `Program.name(…)` (test100)                                     |
| a call, inside a method, whose name a member of the class or an ancestor has | qualified `Program.name(…)`: Harbour's `name(…)` is always the function, C# binds the member first — dialog.prg's `method EnableScanners()` calling scanio.prg's procedure called itself until the stack overflowed (test130) |

#### `HbDiscard<T>`

```csharp
public static class HbDiscard<T>
{
    public static ref T Value => ref new StrongBox<T>().Value!;
    public static ref T Seed(T v) => ref new StrongBox<T>(v).Value!;
}
```

Once any caller passes `@x`, the slot is `ref T` for every caller, and
C# `ref` demands a writable storage location of exactly that type.
Callers who never wrote `@` have no such thing — and Harbour says
their variable must stay untouched anyway. `HbDiscard<T>` is that
storage location:

- **Why generic.** `ref` is invariant, so the throwaway must match the
  parameter exactly, nullable included (`HbDiscard<decimal?>`).
- **`Value`** serves an omitted slot or a literal:
  `Foo(a, ref HbDiscard<decimal>.Value)`. The callee's input is
  Harbour's NIL, C#'s default; the write-back lands in the throwaway
  (test146).
- **`Seed`** serves a bare variable passed without `@`:
  `Foo(ref HbDiscard<decimal>.Seed(nX))`. It is a ref-returning
  method, so the whole expression is a legal `ref` argument: the
  callee sees `nX`'s value as input, its write goes to the throwaway,
  and the caller's `nX` is untouched — Harbour's by-value semantics in
  one expression, with no brace block.
- **A variable of its own for each use.** `Value` and `Seed` each make
  a new `StrongBox<T>` and hand out a ref to its field, which lives as
  long as the callee holds the ref. One shared slot per type, which it
  was, made two by-value arguments of one type in one call the same
  variable (EasiPOS's Plu() read the paid PLU's number as the paid sale
  type, and the free happy hour item lost its sale type), and let
  anything the callee called change the parameter it still held. The
  price is one small allocation per such argument.

In the easipos corpus: 616 `Value` sites, 15 `Seed` sites, five closed
types.

#### The short overload

A Harbour function that writes to a parameter meant for `@` callers
is still callable by everyone who omits that argument. buildno.prg's
`GetQty` writes `lDecimalQty := slDecimalQty` for the one caller that
wants the flag, while four callers just write `GetQty()` for the
quantity. In C#, once the slot is `ref bool`, every call must supply a
`ref` argument — `GetQty()` will not compile.

So beside the canonical the emitter writes a second, shorter method
of the same name: only the parameters before the first `ref` slot,
each with a default, throwaway locals for the `ref` tail, and a
forwarding call. C# picks it by argument count.

```csharp
public static decimal GetQty(ref bool lDecimalQty)      // canonical
{
    lDecimalQty = buildno_slDecimalQty;
    return buildno_snQuantity;
}

public static decimal GetQty()                          // short overload
{
    bool _arg0 = false;
    return GetQty(ref _arg0);
}
```

Here the first `ref` is parameter 0, so the prefix is empty and the
short overload is parameterless. It returns what the canonical
returns, `decimal` here, so a short call is as typed as a full one
(test149; declared `dynamic` until 2026-10-14, it cost EasiPOS 115
typed results). With a prefix — adtdata.prg's
`ADTPlu(oLine, lTemporary, @cAuditStr, nSign)` — the two slots before
the `ref` are kept, in the canonical's types (not `dynamic`, so a
wrongly typed argument still fails where it should):

```csharp
public static void ADTData_ADTPlu(dynamic oLine, bool lTemporary, ref string cAuditStr, decimal nSign = default)

public static void ADTData_ADTPlu(dynamic oLine = default, bool lTemporary = default)
{
    string _arg2 = null;
    decimal _arg3 = 0;
    ADTData_ADTPlu(oLine, lTemporary, ref _arg2, _arg3);
}
```

Three things to know:

- It covers callers that stop **before** the first `ref`: such a call
  is emitted as written and binds it (`ErrText65(5)`, test150). Until
  2026-10-14 the call emitter padded every omitted slot up to the last
  `ref` as soon as a call had one argument, so only a parameterless
  call reached a short overload and the prefixed ones were dead: of
  EasiPOS's 147 short overloads 138 were bound by nothing, 64 calls
  bound one and 368 were padded; now 36 overloads, 377 calls bound and
  51 padded. A caller that passes the `ref` slot without `@` is
  `HbDiscard<T>` / the shim's business; a caller that stops **between**
  the first `ref` and the end is not covered (that would need one
  overload per arity) and falls to the padding rules above.
- It is emitted only when the scan's call-arity bitmap (the row's
  `A=`) shows a caller that stops before the first `ref`, so a function
  all of whose callers pass the full list gets no dead overload. An
  empty bitmap means no such caller: the scan always precedes the emit.
  A file-static routine's calls are credited to its own `<File>::<Name>`
  row (before 2026-10-14 they were recorded under the bare name, which
  no row holds, so every file-static routine with a `ref` parameter got
  the overload; test146, test150). One rule answers both the
  declaration and the call: `hb_csShortOverloadFirstRef()`.
- When a tail slot carries a declared default (`D`), the short
  overload forwards `null`, not a zero, so the callee's normalising
  local sees "not supplied" — as in Harbour.

Why not two overloads of every ref-taking function instead of the
shim? See [Why not C# overloads?](#why-not-c-overloads) below.

### Non-`@` call sites at by-ref parameters

Harbour treats a parameter as a local copy at the call site **unless
the caller writes `@`**. The function body's write to the parameter
only propagates to the caller's variable when the caller asked for
it via `@`. C# has no equivalent — once a parameter is declared
`ref T`, *every* call site must spell `ref` at that slot, with the
extra constraint that the argument has to be a writable storage
location (variable, field, array element) of exactly the parameter's
type.

That mismatch is everywhere in mature Harbour code. `SubStrR` in
`sharedx` is the canonical example:

```harbour
FUNCTION SubStrR(cString, cSeparator)
   LOCAL nSepPos := AT(cSeparator, cString)
   LOCAL cReturnStr := LEFT(cString, nSepPos - 1)
   // If cString is passed by reference it will be updated
   cString := SUBSTR(cString, nSepPos + 1)
RETURN cReturnStr
```

A couple of `@`-callers want the consumed-tail behaviour; dozens of
other callers want plain "give me the prefix" semantics on field
accesses, array elements, literals, and concatenation expressions —
none of which are ref-able C# storage locations.

The emitter reconciles this with the **ref-shim machinery**. For each
non-`@` arg at a by-ref slot, the call site is wrapped in a brace
block that copies the value into a typed temp, passes `ref temp` to
the canonical, and *discards* the writeback — exactly Harbour value
semantics:

```csharp
// `SubStrR(oKPDevice.cDevice, " ")` at the call site — no `@` on cDevice
{
    string _hbref_cDevice_0 = oKPDevice.cDevice;
    SubStrR(ref _hbref_cDevice_0, " ");
    // no writeback — caller wanted value semantics
}
```

For `@`-marked args, the same shim runs but the writeback fires (the
caller asked for it via `@`). `hb_csCollectRefShims` flags every slot
that needs one; `hb_csEmitShimTemps` declares the temps before the
call; `hb_csShimWritesBack` decides whether to copy the temp back
afterwards (true for `HB_ET_VARREF` / `HB_ET_REFERENCE`, false for
every other arg shape). `tests/test71.prg` exercises all four arg
shapes (`@var`, array element, hash entry, string literal).

Method sends get the same treatment (test91): `oObj:M(@x)` and
`::Super:M(@x)` resolve their row (`hb_csSendCallKey`) and are shimmed
like a function call, the send emitter parking the shim map across the
receiver expression; an assignment whose target is a member or element
(`oObj:cField := Func(@oObj:nField)`) is a statement block too, and a
write-back into an `AS INTEGER` member takes the `(long)` coercion an
ordinary assignment gets. The member's declaration is looked for up the
INHERIT chain whichever way it is reached, through a typed receiver or
through `::`, so a subclass writing a decimal into its parent's `AS
INTEGER` member is coerced too (test153; until 2026-10-16 the `::` rule
read the current class's own declarations only, and TextTranLine's
`::nType := nType` was CS0266).

#### Why not C# overloads?

The obvious alternative is to emit two C# overloads of every
ref-param function — a canonical `(ref T, …)` for `@`-callers and a
forwarding `(T, …) => F(ref t, …)` for plain callers, and let C#'s
overload resolution dispatch on the presence of `ref` at the call
site. It produces noticeably cleaner generated C# (no per-call brace
blocks at all, and the bare expression reads exactly like the source
Harbour). The transpiler tree carries a worked prototype for this in
git history — see commits `0c2a*…ac7*` for the implementation, then
reverted.

Two reasons it didn't replace the shim:

1. **Mixed-ref call sites.** When a single call mixes `@`-marked and
   plain args at different slots of a multi-ref-param callee
   (`SmartCardIO(..., @nSale, oTrn.nVal, @cNo, …)`), neither overload
   matches: the canonical wants `ref` on every observed-`@` slot, the
   value-overload wants `ref` on none. A C# call with a mix of `ref`
   and non-`ref` arguments matches neither, so the plain slots in the
   mix surface as CS1620. To cover every combination you'd need 2^N
   overloads, which scales badly past two or three ref slots.

2. **Type-invariance mismatches.** C# `ref` is invariant: a
   `ref string` argument can't bind a `ref dynamic` parameter even
   though the runtime values are compatible. The shim already
   solves this for `@`-args (declare a `dynamic` temp, seed from the
   `string` lvalue, pass `ref temp`, write back into the lvalue) —
   see `tests/test66.prg` / `tests/test67.prg`. The overload pair
   doesn't help because both sides of the pair have the same per-slot
   type; the mismatch is between the *argument*'s type and the
   parameter's, not between two parameter forms.

The shim handles both cases by working **per slot**: each ref slot is
inspected in isolation against its actual argument and either binds
the canonical directly (matching type, no shim) or gets its own
typed temp. The number of generated methods stays at one per source
function, and call sites read with a small but explicit brace-block
that documents the shim happening.

Rough decision tree at a call site `Callee(arg)`:

```
            ┌──> arg is `@var` / `@obj:member`
            │      ├─ type matches param exactly → emit `ref arg` directly
            │      └─ type mismatches (ref invariance) → ref-invariance shim
            │         (decl temp of param's type, ref temp, writeback)
arg shape ──┤
            └──> arg is anything else (plain var, field, element, literal, expr)
                   ├─ param is by-ref → value-in shim (no writeback)
                   └─ param is by-value → emit as-is
```

#### `/*@*/` at a call site: by value on purpose

On a call argument, `Foo(/*@*/x)` means "I know this parameter is
by-ref; I am passing by value here on purpose." It suppresses **W0020**
("omits '@' on ref parameter") for that one argument. Emission is
unchanged — the argument still passes by value (the faithful discard
default); only the warning is silenced. Detected in the lexer
([`complex.c`](complex.c)) — which treats it as a special token, *not*
an ordinary comment, so it is never filed as a floating
`HB_AST_COMMENT` — and carried on the variable expression
(`HB_EXPRFLAG_BYREFSKIP`, set in the `Variable : IdentName` grammar
action) to the W0020 check in [`gencsharp.c`](gencsharp.c). A formal
parameter reduction (`ParamList`) disarms it, so a declaration-site
`/*@*/` on a parameter, the developer's mark of an out-parameter
(`tools/verify-atref.py` checks it against the reftab), cannot leak into
the body. Place it immediately before the variable argument — see
[`test81.prg`](tests/test81.prg).

---

## Tests

```bat
cd src\transpiler\tests
runtests.bat               rem gen, prg, cs, run: the whole suite
runtests.bat gen           rem regenerate csout/ only
runtests.bat prg|cs|run    rem a single stage
runtests.bat all --full    rem rebuild every test, not only what changed
runtests.bat all --test test151       rem one test (or test45a,test56): its files
                                      rem scanned, emitted, built and run alone,
                                      rem the shared reftab kept; the whole suite
                                      rem once at the end of a change
py errors\run.py           rem the negative tests
```

[`runtests.bat`](tests/runtests.bat) sets up `vcvarsall` and the
Harbour `bin` directory, then calls [`runsuite.py`](tests/runsuite.py)
directly — never through a shell: Git Bash puts `/usr/bin` ahead of
MSVC on `PATH`, so GNU `link` shadows `link.exe` and `hbmk2` fails with
"link: unknown option -- n". Overrides: `HB_TEST_ARCH` (the vcvarsall
target, default `x86` to match the stock Harbour install the tests link
against; not `HB_ARCH`, which is `build.bat`'s), `HB_INSTALL` (the
Harbour prefix providing `hbmk2`), `HBTRANSPILER` (the binary, default
`bin/hbtranspiler.exe`). The suite runs on Windows: runsuite.py's `.exe`
names and runtests.bat's `vcvarsall` are what another platform would
need changed. Each stage prints a results line:

- **gen** (`csout/  regenerated`) runs `tools/test_gendefines.py`
  first, then clears `hbreftab.tab`, scans every source with `-GF`,
  scans again *without* clearing and emits `-GS` into `csout/` — one
  scan alone gives false diffs (test79 emits `Animal` vs `dynamic`).
  The first scan is repeated into a throwaway reftab, and the two tables
  must be byte for byte the same: the pipeline's scan stops when the
  reftab's md5 stops changing, so a table that differed between identical
  scans would run every scan to its pass limit. The transpiler runs one
  process per 150 files, as the pipeline's scan does.
- **prg** (`hbmk2:`) builds each test with `hbmk2` into `prgexe/`: the
  reference.
- **cs** (`dotnet:`) builds HbRuntime with every library's sources, then
  the tests' C# as one assembly, `tests/csexe/suite`: each test's emitted
  files wrapped in a namespace named for it, so every test keeps its own
  `Program`, `Main`, statics and classes, behind a generated `Suite.cs`
  that runs the test named on the command line (`suite.exe test56`)
  after `HbRuntime.SetProgramType()` names that test's `Program` for the
  runtime's reflection. One build instead of 153, and a change to the
  runtime's public surface rebuilds it once.
- **run** (`compare:`) runs both, each test in a directory of its own,
  and compares the C# output with Harbour's.

Builds are incremental — a Harbour exe only when its `.prg`/`.ch` are
newer, the C# assembly only when a staged `.cs` changed or the runtime's public
surface moved; `gen` always transpiles every test, since they share one
reftab — and `runtests.bat all --full` rebuilds everything, the
occasional sweep.

Current counts (2026-10-20): **161 tests (169 source files: eight are
a/b multi-file pairs, each with its tracked reference output under
`csout/`) + 31 negative test files with 78 checks (`errors/run.py`)**.
The `tests/defines/<Name>Const.cs` classes that `gendefines.py` harvests
from the tests' `.ch` and `.prg` files during `gen` are tracked as
reference output too — the C# build compiles them — so a diff there
after a regeneration means `gendefines.py` changed. Its
`defines_map.txt` sibling is an emitter-side intermediate like
`hbreftab.tab` and is ignored.

The test suite is intentionally small and incremental — each numbered
test exercises one feature in isolation. New tests usually expose new
limitations rather than just adding more coverage. Notable test IDs:

| Test      | Feature                                              |
|-----------|------------------------------------------------------|
| 1–9       | Core language: types, control flow, arithmetic      |
| 10–11     | Classes, constructors, `ACCESS`/`ASSIGN`, METHOD     |
| 12–16     | Assorted language features: codeblocks, IIF, etc.   |
| 17        | By-reference parameters (single-file)                |
| 18        | Default arguments, middle gaps, nilable detection    |
| 19a + 19b | **Cross-file by-reference** (multi-file pair)        |
| 20a + 20b | **Cross-file return types + param refinement**      |
| 21        | By-ref scanner idioms                                 |
| 22a + 22b | Cross-file return type + nilable param               |
| 23        | `DEFAULT` command + nilable-bool IF conditions       |
| 24        | Comment preservation through parser edge cases        |
| 25        | Case normalization, `#define` numeric / string, `HB_ET_ALIASVAR` |
| 26        | `TIMESTAMP` type map + STATIC-var name mangling      |
| 27        | Hungarian `tStamp` prefix → `DateTime`               |
| 28–32     | easiposx-surfaced bugs: non-const STATIC init, SWITCH on #define, EXIT+trailing-comment, varargs pipeline, PP trailing-`//` in `#command` |
| 33        | FUNCALL return-type inference                         |
| 34        | Misc type refinement                                  |
| 35        | File-scope MEMVAR → `Program` static field           |
| 36        | Plain / chained / compound `:=` as statements        |
| 37        | Class DATA INIT with trailing `//` comment           |
| 38        | `iif()` as statement with empty branches             |
| 39        | LOCAL / STATIC / class-DATA initializers surviving REDUCE (string+string, CHR+CHR, `{ => }`) |
| 40        | Bare `BEGIN SEQUENCE / END SEQUENCE`                 |
| 41a + 41b | STATIC function file-scope mangling (multi-file pair) |
| 42        | Dynamic member access via `obj:&(name)`              |
| 43        | Multiple classes in one file                         |
| 44        | `--defines-map` → per-source `const` class           |
| 45a + 45b | An array passed with `@` to another file's function is the List itself, no `ref`; a call that stops before it pads the slot |
| 46a + 46b | The same pair, every caller at the full arity        |
| 47        | `--preload-list` header-rule injection; a define the defines map knows stays a name, unless it is conditional |
| 48        | LOCAL used inside a `FOR` body and after it           |
| 49        | `Super` / `className` (incl. `::Super:Method()` → `base.Method()`) |
| 50        | Function-pointer typing via `f` prefix                |
| 51        | `PUBLIC name[size]` sized-array emission              |
| 52        | `x`-prefix USUAL parameters sticky in the reftab     |
| 53        | Value-typed Hungarian params (n/l/d/t) non-nullable  |
| 54        | Paren preservation around nested binary infix ops    |
| 55        | `$` (IN) operator — substring vs hash-key dispatch   |
| 56        | Parameterless overload for a first-param by-ref function |
| 57        | ref-shim — typed lvalue passed to a USUAL `ref dynamic` param |
| 58        | `Self:` access to a `CLASS VAR` → `Class.var`        |
| 59        | Dynamic class reaching an undeclared member → `((dynamic)this).m` |
| 60        | HbRuntime fixes: `Round` / `Len(hash)` / `ASort` block / `Val` |
| 61        | HbRuntime fixes: `AScan` block / `AClone` / `Empty` / `Right` / `StrZero` / `DToC` |
| 62        | File-static function called with an omitted middle argument |
| 63a + 63b | File-static vs same-named global (reftab key collision) |
| 64        | Bare variable passed to a by-ref parameter           |
| 65        | "Discard-the-outputs" overload — omit a trailing by-ref OUTPUT param |
| 66        | ref-invariance shim in both directions + expression context |
| 67        | Array by-ref elision — element mutation needs no `ref`  |
| 68        | ref-shim temp naming from the backing lvalue           |
| 69        | Nested ref-shim blocks — depth prefix avoids CS0136     |
| 70        | Clipper sized-array `LOCAL aFoo[N]` / `STATIC aBar[N]`  |
| 71        | Non-`@` args to by-ref params → value-in / no-writeback shim |
| 72        | `HB_SYMBOL_UNUSED(x)` → no-op at C# emit                |
| 73        | Header `#define`s in CLASS VAR INIT resolve via the Const class |
| 74        | `o<ClassName>` / STATIC `so<ClassName>` infer the specific class |
| 75        | `hb_csTranslateInline` coverage — `iif()`, `NIL`, `<>` inside INLINE / VAR INIT text |
| 76        | Hash key-type inference (`HASH` / `HASHC` / `HASHN`)   |
| 77        | Function-scope STATIC isolation                        |
| 78        | INTEGER inference (Pass 2.5 index / sink candidacy)    |
| 79        | INHERIT-aware type relations in the reftab             |
| 80        | Faithful by-value semantics for un-`@`'d arguments     |
| 81        | Call-site `/*@*/` by-value marker (silences W0020)     |
| 82        | Numeric `#define` type tiering (`long` / `decimal`)     |
| 83        | ORM def-class field typing via `--fieldtypes`          |
| 84        | Harbour float-division semantics over C#-integral operands |
| 85        | Def-class family bases — polymorphic params widen to a typed base |
| 86        | Typed receivers in the reftab's method-send scan — a by-ref param forwarded into a reassigning method keeps its `ref` |
| 87        | Declared defaults — `DEFAULT p TO <const>` / `hb_default(@p, <const>)` lifted onto strict value slots, function / method / short-overload forms |
| 88        | Boundary defaults — non-constant or pre-`ref` declared defaults: `T?` at the boundary, normalising local, alias, reftab `D`, null padding, named post-`ref` gaps |
| 89        | Function-final `RETURN` no path reaches is skipped; a `case` `break;` looks past comment nodes (CS0162) |
| 90        | Method-send gaps — `Class():New(a, , c)` / `::Super:New(a, , c)` resolve the row (INHERIT chain; the parent's for Super) and name the later arguments; a gap nothing can name passes `null` |
| 91        | Ref-shims at method sends — `oObj:M(@x)`, `::Super:M(@x)`, member / element assignment targets, `(long)` write-back into an `AS INTEGER` member |
| 92        | `::Super:M(oDyn)` — a dynamic-typed argument in a `base.` call is cast (`(object)` for a dynamic slot, the slot's type otherwise) so C# binds the call statically (CS1971) |
| 93        | `Class():New(args)` call sites refine the constructor's own slots — the walker types a `Class()` receiver as the class |
| 94        | Sends on typed receivers: `X():New(a):Run()` parenthesised as a receiver; `X():New(args)` on an Init-only class calls Init; members emitted in their declared spelling; a member declared only on a subclass read through `(dynamic)` |
| 95        | By-ref shapes: a function-returning receiver resolves the row and an omitted trailing `ref` slot takes the discard; a literal / member access at a by-ref slot inside WHILE or ELSEIF uses the inline discard; a shim write-back into an INTEGER local takes `(long)` |
| 96        | FOR EACH: a body reading `x:__enumKey()` / `__enumValue()` iterates `HbRuntime.HbEnumPairs`; a hash, string or unknown enumerable yields VALUES through `HbRuntime.HbEnumValues`; arrays iterate directly |
| 97        | `MESSAGE Len METHOD StackLen` — a parameterless alias is a C# property (bare `o:Len` works on typed and dynamic receivers; `o:Len()` drops its parentheses), one with parameters an INLINE method; an alias returns its method's type; INLINE methods get reftab rows; a method sent without parentheses is emitted as the call it is |
| 98        | `(long)` coercion into an integral lvalue covers a file STATIC seeded from a define, the compound `+=` family and the assignment the ref-shim block emits; `FOR i := 1 TO ( n := Len( a ) )` keeps its parentheses (CS0266, CS0131) |
| 99        | A send on a receiver of unknown class asks the reftab whether the name is a method everywhere (bare send gets `()`) or a member everywhere (empty `()` dropped); ACCESS / ASSIGN INLINE bodies emit as real accessors; the inline translator maps a single-colon send |
| 100       | A user-function call whose name a local or parameter shadows is qualified `Program.name(…)` (CS0149); `dDate++` / `--dDate` on a DATE or TIMESTAMP operand emits `d = d.AddDays(±1)` (CS0023) |
| 101       | Date arithmetic and string ordering, which C# has no operators for (CS0019): `d1 - d2` emits the day count `(decimal)(d1.DayNumber - d2.DayNumber)`, `d ± n` / `n + d` / `d += n` emit `AddDays`; `<` `<=` `>` `>=` on strings emit `StrCmp(a, b) <op> 0`, an exact ordinal comparison (the test runs under SET EXACT ON, as EasiPOS does; Harbour's EXACT OFF prefix rule is not reproduced). Operand types from the emit-side probe: declared locals and parameters, DATA members, reftab member rows and return types, hbfuncs.tab |
| 102       | A file-static variadic function (one reading `PCount()`) re-binds its named parameters from `hbva` like a public one — the re-bind used the bare name where the row is `file::func` (CS0103 ×10, trace.prg); `PCount()` inside a widened function is `hbva.Length`, not the runtime stub that returns 0 |
| 103       | A parameterless `METHOD ToString()` emits `public override string ToString()` — it is object.ToString (CS0114); `X():New()` types the receiving local as X only when X is a class in the reftab, so a local from an RTL class function (`hbClass()`, `TOleAuto()`) stays dynamic instead of naming a C# type that does not exist (CS0246) |
| 104       | W0018 in the scan walk: a call passing more positional arguments than the callee declares warns at `-GF`, where the gate reads it — free functions, method sends on typed receivers, and a method the class only inherits (resolved through the parent links); the emitter still drops the extras, so both sides run |
| 105       | `#pragma BEGINCSHARP` … `ENDCSHARP`: C# carried in the .prg under `#ifdef __HB_TRANSPILER__`, captured as a raw stream and emitted verbatim at namespace level; a class the block names in `partial class X` is emitted `partial`, and `Program` is |
| 108       | A contrib library's name the program defines itself (`Random`, `FileSize`, both hbct's) is the program's function, called as any user function in its declared spelling — Harbour's linker takes a library member only for a symbol no object file defines |
| 109       | A function the program defines is the program's even where hbfuncs.tab routes the name to HbRuntime (`Pow`, `StrCmp` — helpers HbRuntime.cs declares for the emitter): the call is to the program's own function, as Harbour's linker has it; the rule test108 applies to a contrib name |
| 110       | A codeblock with several expressions runs all of them: `{\|\| a(), n := 0, x }` is a statement lambda, each expression but the last a statement, the last returned; a `...` block runs them all before `return null`. The emitter had written only the first, so EasiPOS's Z resets read each row and never zeroed it |
| 111       | A FOR loop counts in the direction of its step's sign: a constant step (`hb_compExprAsNumSign`) picks `<=` or `>=`, a negative decimal literal included; any other step is `ForTest(i, end, step)`, tested on every pass with the end evaluated before the step. `STEP nStep` with a negative nStep had looped forever on `<=` |
| 112       | `hb_ADel(a, n, .T.)` / `hb_AIns(a, n, x, .T.)` pass the array by `ref`, as `AAdd` / `ASize` do, so it shrinks and grows — a local, a typed DATA, an `x`-named (dynamic) DATA and a parameter the routine resizes. Every EasiPOS call passes `.T.` (the sale buffer's line delete and insert), and without the `ref` the C# array kept its length |
| 113       | A hash is .NET 9's `OrderedDictionary` — Harbour's default hash keeps insertion order across deletes, where a `Dictionary` reuses the deleted slot — `<long, dynamic>` for a numeric-keyed one, the key cast at the subscript; HbRuntime converts a key to the hash's key type (7 and 7.0 are one key); `hb_HKeyAt`, `hb_HPos`, `hb_HSet`, `hb_HGet`, `hb_HClone` (deep, as `AClone` now is), `hb_HKeepOrder`; `$` finds nothing for an empty string |
| 114       | `BREAK` throws `HbBreak` carrying its value, a plain `BEGIN SEQUENCE` catches only that, `WITH { \|e\| break(e) }` catches every exception and RECOVER USING gets `HbError.From`'s Error object (zero divisor: 5 BASE 1340); ALWAYS without RECOVER lets the BREAK go on; a BREAK in RECOVER goes to the next sequence out; `Break()` in a block reaches its sequence through `Eval()`; `ErrorBlock()`. BREAK had been `throw new Exception(x)`, RECOVER USING got the .NET exception, and WITH was dropped |
| 115       | Threads: `THREAD STATIC` is `[ThreadStatic]`, each thread its own from the declared value; `@Func()` of a STATIC function names its mangled C# name; a codeblock around a call Harbour returns NIL from (`{\|\| hb_idleSleep( n ) }`) compiles, HbRuntime's procedures returning null; `QUIT` in a thread ends only that thread and a `BEGIN SEQUENCE WITH` does not take it. The suite builds a test that calls `hb_threadStart` with Harbour's MT VM (`-mt`) |
| 158       | An error in a thread keeps its traceback: FuncPtr() (the thread's function) and InvokeBlock() (a block) call through compiled delegates, not reflection, so the error block, run before the stack unwinds, sees the routine that failed and its caller, as Harbour's does |
| 159       | A LOCAL with no initialiser is `T name;` where C# sees it assigned before every read (assigned first, both IF branches, every CASE with OTHERWISE, a FOR counter, a codeblock created after), its type's default where a read may come first (an IF without ELSE, a loop body's assignment, a SEQUENCE body's, `@x`, the right operand of .AND.): `0`, `false`, `null`, a date's `default` |
| 160       | A LOCAL initialised with one `new` of its declared type is `var` (an array literal, a hash literal, an empty one of each, a class's New()); a scalar, a function's result, a call on the new object and an empty FIXED array keep the type written out; an empty literal is the type's empty instance |
| 161       | A LOCAL is declared in the innermost block that holds all its uses, before the first: a constant-initialised one first read in a branch, one first assigned there (one statement, `var` for a `new`), one first assigned in a loop's body, one used in both branches of an inner IF, a counter used only by its loop (in the header), FOR EACH variables (the foreach's own, or declared from the element), a RECOVER USING variable, one at the routine's own level (joined), one in a routine reading `MEMVAR->x`. At the top: one a loop reads before assigning, one a codeblock made in a loop uses, one initialised by a call, a counter read after its loop |
| 162       | HbRuntime's whole-number functions return long: an `i` name takes one uncast, an index local AScan() fills is long (Pass 2.5 reads hbfuncs.tab's INTEGER), `/` of two keeps the fraction, and `+` of two whole numbers is whole, of one and a literal a number, of a date and one a date |
| 163       | `AS ARRAY OF INTEGER` and `AS ARRAY OF ARRAY OF STRING` on a member, a local, a parameter and a FIXED array: a `List<long>` (a FIXED one a `long[]`), its element a long; a row an array of strings, a value a string |
| 164       | Typed lists: an array of strings and an array of those are `List<string>` / `List<List<string>>` (a member with `INIT {}`, a method's and a function's declared return, an empty and a nested literal); an undeclared `a` local, `a` parameter and function given one become one; AAdd() and FOR EACH over one; AClone() of one is a copy of the same type, its rows copied too; a local given a typed list in one branch and a plain array in the other is `dynamic` |
| 165       | A generic function: `AS ARRAY OF T` is `List<T> Join165<T>( List<T>, List<T> )`, called with whole numbers, strings, rows of strings and a plain array; a literal argument, an empty one too, built as the list the other argument binds T to; the call's result that list |
| 166       | Array names: `ai`, `an` and `ac` (a static's `sai`) a `List<long>`, `List<decimal>` and `List<string>` on a local, a static, a parameter, a member and a record's field, their literals typed; `AS ARRAY OF STRING`; AAdd() of a whole literal into a `List<long>`, hb_AIns() and hb_ADel() with lAutoSize on value lists; hb_default()'s and hb_defaultValue()'s `{}` the value's own type, a static left NIL read through a function |
| 167       | `Array( n )` and `LOCAL a[ n ]` for a typed list: an `an`, `ai` or `ac` name, or `AS ARRAY OF`, makes a `List<decimal>`, `List<long>` or `List<string>` of n blanks (`ArrayOf<T>( n )`), a plain name's stays an array of NIL |
| 168       | A list of records: `AS ARRAY OF RECORD X` is a `List<X>` on a local, a parameter and a caller-typed one; its literal, AAdd(), FOR EACH, `Array( n )`, and an AScan() block whose `a` parameter is the record |
| 169       | A list of a class that stands alone: `AS ARRAY OF CLASS X`, X with no parent and no subclass, is a `List<X>` on a local, a member, a parameter and a function's result, its literal and AAdd() the objects; a list of a class with a subclass stays a `List<dynamic>` |
| 170       | A record written by hb_jsonEncode() is the array of its fields: alone, in a list of records, nested in another record, as a hash's value and as an element of a plain array |
| 176       | Handles: a `p` name ending in a kind (`pSocket`, `pListenSocket`, `pWorkThread`, `pMemDBConnection`, `pCountDBStatement`, `pQueueMutex`, `pStateLock`) is the runtime's class of it on a local and a parameter, `AS HANDLE OF SOCKET` (`DBCONNECTION`, `DBSTATEMENT`, `THREAD`, `MUTEX`) declares a function's return, and a `p` name of no kind stays opaque |
| 177       | A whole number earned from another: `FOR j := i + 1`, `FOR k := j + 1` and a local set from a loop variable are `long` once the variable they start from is; one set from a fraction stays `decimal`; a `SWITCH` subject with whole case labels and a local set from a whole file static are `long` |
| 178       | Directory()'s entries are the runtime's record DirectoryEntry: `aDir[ i ][ F_NAME ]` is the name field in a plain `a` local, a FOR EACH, a codeblock's parameter and an untyped parameter the list is passed to |
| 179       | `@Name()` names its function to the C# compiler: `nameof()` for the program's own, the class and `nameof()` for a runtime function (`@Upper()`), called through `:exec()` from a local and a parameter |
| 180       | A function pointer declared `AS FUNCTION Name` is a delegate of Name's signature, a parameter and a local: `@Other()` given to it is a lambda, `f:exec()` a direct call with a left-out parameter passed as its blank, a procedure an `Action<>`; an undeclared pointer is the untyped one |
| 183       | Ordering two values the program leaves untyped (`x` parameters, elements of a plain array, a block's result against an `x` member, a function that answers any type): `HbRuntime.Cmp( a, b ) <op> 0`, which orders strings, logicals, numbers and dates as Harbour does. EasiPOS's ORM compared a string scope with `<=` through `dynamic` and stopped with an argument error |
| 184       | A function that answers a value of its default's type: `xDefault AS T` and `AS T` make `T Pick184<T>( …, T xDefault )`. The type by the default (a string, a whole number as `0L`, a decimal, a logical, a list), the default itself for a missing key, a whole decimal taken for a whole T, NIL as the type's zero, and T bound by a list and a default together |
| 185       | A method that answers a value of its default's type: `METHOD Take185( cKey, xDefault AS T ) AS T` is `T Take185<T>( … )` in a class that is not generic, called through Self and through an object, with a string, a whole number, a decimal, a list and a logical as the default |
| 186       | A shape: `SHAPE X( Key AS … )` is a class of a field per key, a literal under the declaration `new X { … }`, nested shapes, a list of them and a typed hash as keys' values, `{ => }` built key by key, a string literal subscript the field; `AS SHAPE` holds any; held untyped it is still a hash to ValType(), hb_HHasKey(), hb_HGetDef(), Len(), a subscript by a variable and hb_jsonEncode(), on its own and inside a plain hash |
| 187       | A shape's OPTIONAL keys: left out of a literal, set by a subscript and inside an IF; a number and a logical (a property over a nullable field) and text (`[HbOptionalKey]`); there to hb_HHasKey(), Len(), hb_HGetDef(), hb_HKeys() and hb_jsonEncode() once they have a value, typed and through an untyped value |
| 188       | A shape of 70 keys, the last OPTIONAL: every key a field, the optional one there once set, the keys past the 64th written and read; `AS ARRAY OF SHAPE` with no name, a `List<HbShape>` of shapes of two kinds as a local and as another shape's key, written as JSON in their order and read back through hb_HGet() |
| 189       | A shape's key declared `AS USUAL`, a `dynamic` field: an envelope whose body is a shape, a list, a number, text, nothing and a logical in turn, written as JSON as what it holds and read back by key; an OPTIONAL key after it still the last on the wire |
| 190       | A wrapper's method calls the method of the same name on what it wraps, an object of no known class (a connector's proxy): the only row of that name is the calling class's own, which names the gaps of the call but does not type its arguments, so text passed where the wrapper's own parameter is a whole number is not cast `(long)` |
| 191       | An INLINE method's parameters typed by their names, as a method's are: `cLabel` a string, `iCount` a whole number, `xExtra` dynamic, in the C# method and in the reftab row a caller is checked against |
| 116       | A core function whose hbfuncs.tab return type is `-` (its C# returns dynamic, void or a class) says nothing about the local it initialises, so the Hungarian prefix decides: `hb_HClone` a hash, `hb_HKeys` an array, `hb_HGetDef` into an `n` name a number and into an `x` name dynamic; a typed row (`hb_ntos`, STRING) still types the call |
| 117       | A method that returns only Self, or Self and NIL, is typed as its own class rather than dynamic (`New()`, `Init()`, the chaining methods): the C# signature and the reftab row both say the class, a child that redeclares it overrides covariantly, an inherited New() still types its caller through the constructor cast, and a method that returns Self among other kinds stays dynamic |
| 135       | A FOR EACH's C# temporary takes its loop variable's type: a string, an array, a hash, a decimal, and an integer that takes a whole decimal (`10 / 2`), which the `dynamic` temporary's implicit conversion refused |
| 144       | `X():Method()` with no arguments: `X():Init()` answers what `Init()` returns (NIL when it fails, the object when it succeeds, also as a receiver), where `X():New()` answers the object; `X():Start144()` on a class with neither New nor Init runs the method |
| 143       | `#ifdef`, `#ifndef` and `defined()` as Harbour answers them: the file's own define (with and without a value), a header's, one a header defines under its own `#ifdef __HARBOUR__`, one a nested header defines, the header seeing the file's define made before the `#include`, `#undef`, and a name nothing defines (test143.ch, test143b.ch) |
| 142       | A member declared a dynamic class whose name says nothing (`VAR oHeld AS CLASS Bag142`) reaches the bag through `((dynamic)…)`; `X():New()` uncast when X's own New() answers X, an inherited one cast; a method sent an argument past its parameters through a receiver C# cannot type runs, the extra dropped |
| 141       | Typed codeblocks: a parameter typed by its name (`nValue`, `iWhole`, `cWord`, `oParcel141`) or by the declared array AScan, AEval and ASort scan (`x`, both of ASort's), the result `bool` for a comparison and `string` for a string expression, a local initialised with a block declared with the lambda's signature; a number held as `long` reaching a `decimal` parameter and one held as `decimal` a `long` one through HbRuntime's InvokeBlock; a string parameter left out is NIL |
| 138       | (pair) Downcasts across files: a parameter named for its class keeps it although its first caller, scanned before the classes' file, passes the parent; a member only a subclass declares, read off an element of a declared array, is not cast |
| 137       | Downcasts: a subclass's name or declaration given its parent keeps its class and the C# casts, for a view by name and by declaration, a local's initialiser, a parameter named and one declared, a declared member and a declared return; an element of a declared array is not cast |
| 136       | Declared types, `AS CLASS X` and `AS ARRAY OF …`, in every position: locals, parameters, file and routine statics, members, a function's and a method's return; element sends cast to the declared class, FOR EACH variables typed by the array's element type |
| 134       | A class that sends `::&( name )` to itself (a dynamic class, `HbDynamicObject`) is its own C# type: a parameter, member, local and Self return of it are typed, its declared members and methods are sent statically, a member no class declares goes through `((dynamic)o)`; a class that sends a macro to another object is not dynamic |
| 133       | The ORM models are named `<Stem>Table` after their factories (`=model` rows); an `o<Class>` or `o<Model>` parameter no caller refines is declared as that class |
| 132       | A method's return type reaches its caller through a send (`RETURN oObj:Label132()`, `x := oObj:Reading132()`), as a function's does through a call |
| 131       | (pair) A member, a method and a defaulted method a subclass inherits from a class in another file are ordinary C# member access, not `((dynamic)this)` |
| 130       | Inside a method, a call to a function that a member of the class or an ancestor names is the function: `Program.Wake130()`, where C# would bind the method and recurse |
| 129       | A call to one of the file's STATIC functions takes its return type (a class named after the file notwithstanding), so two callers widen a slot to their common ancestor; the emitter infers from seeded parameters (a numeric parameter given an INTEGER result stays decimal); a USUAL initialiser leaves a committed prefix its type |
| 128       | A gap in a send on a receiver of unknown class is named when every class declaring the method gives it the same parameters: the declared default, not a `null` |
| 127       | A hash keyed by numbers is named `hn<...>` / `shn<...>`: a local (`{ => }` initializer included), a file static, a member and a parameter are `OrderedDictionary<long, dynamic>`, a key of no known type taken as the name says; an `h` name beside it keyed by strings |
| 126       | SWITCH falls through as Harbour's does: stacked labels (a comment between them), a body without EXIT running into the next CASE and into OTHERWISE, the last CASE empty; on a string, a number and a dynamic value |
| 125       | Harbour arrays are `List<dynamic>`: `AAdd` / `ASize` / `hb_AIns` / `hb_ADel` grow and shrink the array every holder shares (a second variable, an element of another array, a member), with no `ref`; literals and `Array()` of every dimension; FOR EACH sees an element the body adds; an array parameter passed to `AAdd` is not `ref` |
| 124       | `X():New( ... )` on a class that declares only `Init()` answers the object even when `Init()` returns NIL (`HbRuntime.Initialised`); `X():Init( ... )` answers `Init()`'s result |
| 123       | A subscript in an INLINE method is rebased as one in a method body: a literal, a parameter, a member, an expression, two dimensions and an assignment into an array; a hash's string-literal and `c`-named key passed as they are |
| 122       | A `DESTRUCTOR` runs when its object is dropped and collected (a value-returning one through a lambda); a READONLY member assigned by its own method, and a PROTECTED READONLY one; a `MODULE FRIENDLY` class's protected members written by a function of its file; a method implemented as `PEEK122` under a declared `Peek122` is defined and called as declared |
| 121       | `i` members (`VAR iCount INIT 0` is `long`, a decimal written into one is cast from inside the class and out); `@iX` into an `n` parameter and `@nX` into an `i` one (the shim seeds and writes back with a cast); a division of a call returning `long` stays Harbour's; an `n` local initialised from `hb_bitAnd` or an integral define that later takes a fraction is `decimal`; a bit setter returns `long` into an `AS INTEGER` member; members written bare, `this.` only where a parameter or codeblock parameter shares the name, in method and INLINE bodies |
| 119       | An `IIF()` is the type its two branches share, as C#'s `? :` is: two numbers a number (a whole one beside a decimal widens), two strings a string, the hash family merged; a NIL branch or two unrelated types still dynamic. settflag's and buffflag's 100 bit setters, `RETURN IIF( lx, hb_bitOr(…), hb_bitAnd(…) )`, had all returned dynamic |
| 120       | The `i` prefix: a whole number, C# `long`, for a local, a static, a parameter and a return, whatever number initialises it; a decimal assigned or passed to one is cast, an `i` or other integral variable is not |
| 107       | `#pragma BEGINCSHARP` inside a routine: a block that is not a type declaration is C# statements, emitted where it stands — a method body, a function, an IF's body — re-indented; one ending in `return` drops the unreachable Harbour RETURN after the guard. A comment-only block stays file scope (test105 unchanged) |
| 106       | A contrib library's function is routed to that library's class (`HbWin.wapi_Sleep(1)`), a core function stays on `HbRuntime` (`Upper(…)`, bare); the suite compiles every `libraries/<lib>/` source, stubs included, into its runtime assembly |

Negative tests live under `tests/errors/` and are run by `errors/run.py`.
Each must surface a specific **warning** on stderr during `-GS` — the
test asserts the warning is emitted, *not* that codegen hard-fails. Most
are `W0016` unsupported-construct cases (the emitter substitutes a
placeholder and keeps the rest of the file — see
[Unsupported constructs](#unsupported-constructs)); the rest flag a
source smell that codegen still handles — except `E0100` and `E0101`,
the errors, where the file fails and the test asserts the error line:

| Test                          | Warning | Flagged                                                  |
|-------------------------------|---------|----------------------------------------------------------|
| `alias_stmt.prg`              | `W0016` | Workarea `ALIAS->( expr )` as a statement               |
| `alias_expr.prg`              | `W0016` | Workarea `ALIAS->( expr )` in expression position       |
| `macro_expr.prg`              | `W0016` | `&name` macro substitution                              |
| `comma_op.prg`                | `W0016` | `(a, b)` comma operator in expression position          |
| `array_ref_noreassign.prg`    | `W0023` | Redundant `@` on an array param the callee only mutates element-wise |
| `hungarian_mismatch.prg`      | `W0024` | Assignment whose RHS type contradicts the lvalue's Hungarian prefix |
| `equal_assign.prg`            | `E0100` | `nX = 5` — assignment is `:=` (an error: the file fails) |
| `equal_compare.prg`           | `E0100` | `IF cMessage = "~"` — comparison is `==`                 |
| `equal_for.prg`               | `E0100` | `FOR nI = 1` — the counter is assigned with `:=`         |
| `seq_with_block.prg`          | `E0101` | `BEGIN SEQUENCE WITH` a block that is not the break idiom |
| `switch_break.prg`            | `W0033` | A bare `BREAK` ending a `SWITCH` `CASE` (C's `break`)     |
| `thread_static_init.prg`      | `W0034` | A `THREAD STATIC` initialised to something a second thread would not see |
| `integer_fraction.prg`        | `W0024` | An `i` name given what may hold a fraction: assigned, passed, `/=`, `*= 1.5`, a FOR STEP; and exactly those five, the `Int()` lines quiet |
| `hash_key_name.prg`           | `W0035` | A number as an `h` name's key, a string as an `hn` name's, a numerically keyed literal given to an `h` name; exactly those three |
| `x_subscript.prg`             | `W0036` | An `x` name subscripted by a number; the same value through an `a` name, and by a string, quiet |
| `fixed_record.prg`            | `W0041` `W0046` | A record's literal by count and field, a string into an integer field, a plain array into a record or a FIXED array, a FIXED array grown or cut; a record read by a variable or an out-of-range subscript, given to Len(), walked by FOR EACH; the quiet lines quiet |
| `character_decl.prg`          | `W0050` | CHARACTER in a record's field, a member, a member's array, a method's return and parameter, a function's, a local (CHAR too), a hash's value and key, an array of arrays: once on each such line; STRING quiet, a name containing Character quiet |
| `funref_missing.prg`          | `W0051` | `@Name()` of a function guarded out of the C# build, and of two nothing defines; this file's functions (a STATIC one too) and the runtime's, quiet |
| `date_minus_untyped.prg`      | `W0052` | a date less an element of an untyped array and less an `x` parameter, an `x` parameter less a date; two dates, a date less a number, two untyped values, quiet |
| `typed_hash.prg`              | `W0041` `W0035` | A value of another type into `AS HASH OF RECORD X`, a plain hash into a typed one; a key of the other kind, a literal keyed the other way, a declaration whose key kind contradicts the name; the quiet lines quiet |
| `shape.prg`                   | `W0041` `W0046` `W0021` | A shape's literal without a key, with one the shape has not, with a value of another type; a plain hash into a shape and into `AS SHAPE`; text and a decimal under a whole-number key; a key read that the shape does not declare; NIL for an OPTIONAL key, in a literal and in an assignment; a key declared with no type; the quiet lines quiet |
| `typed_list.prg`              | `W0041`         | A number into a list of strings, by literal and by AAdd(); a plain array into a typed list and into a list of lists; a decimal into a `List<long>`, ASize() and ADel() on one (hb_ADel/hb_AIns with `.T.` quiet); a number into a local inference made a `List<string>`, by a statement and by an assignment inside a condition; a plain array, a literal holding a number and an untyped value for a parameter another call made a `List<string>`, an untyped value for one its name declares; a literal of strings and NIL quiet |
| `list_escape.prg`             | `W0041`         | AClone() of a `List<string>` given to a file static C# holds as a `List<dynamic>`; the same list given to a `dynamic` local quiet |
| `generic.prg`                 | `W0041` `W0040` | A generic function's call: a list of strings, a plain array and a FIXED array beside a `List<long>`, a decimal in a literal bound to one; T nested, on a member and on a method's parameter; a plain array with a literal, an empty literal bound by the other argument and a local of the function's own T quiet |
| `array_names.prg`             | `W0035` `W0041` | An `ac` name declared an array of integers; a plain array assigned to an `ai` local and passed for an `ac` parameter, a decimal AAdd()ed to an `ai` one, ASize() on an `an` one; a FIXED array of the same elements, a decimal and a whole number into an `an` list quiet |
| `self_undeclared.prg`         | `W0037` | `Self` sending to a member the class does not have; `Init`, a declared and an inherited member, and a dynamic class, quiet — scanned (`-GF`) with a reftab of its own |
| `foreach_after.prg`           | `W0038` | a FOR EACH variable read after its loop, after EXIT and after a nested loop; one assigned first, and one bound again by a second loop, quiet |
| `foreach_integer.prg`         | `W0039` | an `n` FOR EACH variable made an integer by keying an `hn` hash; an `i` one and a decimal one quiet |
| `declared_types.prg`          | `W0040` `W0041` | a local's and a member's class nothing defines; another class, a string and a number assigned, put into a declared array, passed and returned; a subclass, a parent (a downcast) and a value of unknown type quiet, and a PROCEDURE with a declared parameter parses (two `-GF` passes on a private reftab) |
| `cond_unread.prg`             | `W0042` | a `#ifdef` after an `#include` of a header the transpiler cannot find; exactly that one warning |
| `reconcile_shared.prg` `reconcile_a.prg` `reconcile_b.prg` | `W0045` | one file built twice, each build with its own caller and table: before `--reconcile` the C# signatures differ, after it they are identical (by-ref plus the short overload from either build, two classes merged to their ancestor), and two classes with no common ancestor are W0045 once each way |
| `omitted_default.prg`         | `W0043` `W0044` | a parameter a caller leaves out handed on to a declared default, and an `x` value to a constant one; the same default declared on the forwarding parameter, every caller passing it, a callee default of 0, and a number passed, quiet; exactly the two, on two scan passes |
| `rename_param_*.prg`          | (a row)  | a parameter renamed to a name that names a class (`oLine` → `oItemLineRn`) takes that class on a warm scan, where the reftab still holds the type its callers gave the old name (the two files scanned in turn on a private reftab; run.py reads the row) |

### The runtime library — `rtltest/`

The suite above tests the emitter. [`rtltest/`](rtltest/) tests the
library the emitted code calls: HbRuntime, Harbour's core runtime in
C#. Its oracle is Harbour's own regression suite,
[`utils/hbtest`](../../utils/hbtest/) — some 5,000 `HBTEST <expr> IS
<result>` assertions over the runtime library — plus our own, in the same
form, for what hbtest does not cover.

```bat
cd src\transpiler\rtltest
py extract.py                 rem hbtest + own/ -> generated/, manifest.tsv
runrtl.bat                    rem Harbour and C# builds, run, compare
runrtl.bat all date own_bits  rem just these modules
runrtl.bat --full             rem every module built from nothing
```

- [`extract.py`](rtltest/extract.py) runs each `utils/hbtest/rt_*.prg`
  and `own/own_*.prg` through Harbour's preprocessor, which resolves the
  `#ifdef`s and turns every assertion into `TEST_CALL( "<expr>", {||
  <expr> }, <result> )`, and writes the module back to
  `generated/` whole — rt_file's assertions share a file handle, so the
  statements between them are part of the test — with each TEST_CALL
  given its id, the assertion's line in the original (`rt_str:68`), or
  commented out with the reason it is not run. `manifest.tsv` gives
  every assertion a disposition: `run-fn` (every core function it calls
  is one the application calls — easipos-transpiled's
  `notes/hbruntime.txt`), `run-op` (no function: operators and the VM, a
  second tier that is reported but does not gate), `rte` (expects a
  runtime error: a wrong-type argument is a compile error against a
  strict C# signature), `unsupported:*` (memvars, macros, aliases, class
  internals, hbtest's C helpers, the GET system, and a single `=`, which
  the transpiler refuses — E0100) and `out-of-scope` (a
  core function the application does not call). The statements between
  the assertions follow the same rule — one that needs a macro or an
  out-of-scope function is the setup of assertions that are not run, and
  is commented out on both sides — and so do the module's helper
  routines: one calling an out-of-scope function is out of scope itself,
  with every assertion that calls it. Each assertion also has a
  *subject*, its outermost core call (`Str( Val( "1." ) )` tests `Str`),
  which `status.tsv` charges it to.
- [`harness.prg`](rtltest/harness.prg) is TEST_CALL: it evaluates the
  block and compares as hbtest's `ResultCompare` does, printing `<id>
  PASS`, `<id> FAIL <result> | <expected>` or `<id> RTE <error>`. The
  Harbour side catches errors with `BEGIN SEQUENCE`; the C# side with a
  try/catch in `#pragma BEGINCSHARP`, so a stub's exception fails one
  line, not the run.
- [`runrtl.py`](rtltest/runrtl.py) builds each module with hbmk2 and
  runs it — `hbref/<name>.txt` is the reference, tracked as `csout/` is —
  then transpiles it and builds it against HbRuntime **alone**, with
  no generated stubs: a function HbRuntime does not implement is CS0103.
  Compile triage comments out the TEST_CALL each error falls in and
  retries until the build is clean; those assertions are *quarantined*,
  with their CS code. An error on any other line stops the module — it
  needs a ruling or a fix. Then the C# program runs and each id is
  compared: `pass`, `fail`, `quarantine`, `missing` (the program stopped
  before it — the report names the exception, since a statement between
  assertions has no guard, or the hang: a program still running after
  120 s is killed with its process tree, the output so far kept) or
  `harbour`. A module is built again only when what it is built from
  changed, by a stamp of its inputs under `work/`: the Harbour program
  when its source, the harness or hbmk2 did; the C# one when its
  source, the harness, the transpiler or HbRuntime's surface did, the
  surface being HbRuntime's reference assembly, which a change inside a
  function leaves as it was. After such a change each module takes the
  new `HbRuntime.dll` by a copy and its quarantine stands; every C#
  program runs every time. `--full` builds everything from nothing. The
  reference is what the
  Harbour 9.0 ships with (`%USERPROFILE%\dev\harbour-3.2.0dev`) *does*:
  where it misses hbtest's own expectation, C# matching it is a pass.
  `status.tsv` sums it per function with the application's call counts;
  `work/failures.txt` lists every assertion that is not a pass.
- `rulings.tsv` records decisions, each with its reason: `quarantine`
  (commented out on both sides), `divergent` (runs; C# differs by design
  and it does not gate), and `exclude` for a whole module (`rt_class`,
  Harbour's own object runtime) or one routine of it
  (`rt_misc/HB_TString`).

Our own tests, `own/own_<family>.prg`, are written exactly as hbtest's
(`#include "rt_main.ch"`, `HBTEST <expr> IS <result>`), and Harbour runs
them first: an expectation Harbour does not meet is a wrong test.

---

## The pipeline's scripts

Every script of the pipeline, easipos-transpiled's and this
directory's: what it does, what it reads and writes, and when it runs.
**When** is one of: a **check** stage (easipos-transpiled's `check.py`
runs it; the check is the gate before a commit), **called** by another
script, **on demand** (run by hand when its trigger comes up), a
**rewrite** (it changes 9.0's source: a dry run unless `--apply`, the
result read and checked by hand, kept while 9.0 still gains the code it
rewrites) or an **analysis** (read-only: a report printed or written
under `notes/`). easipos-transpiled's paths are relative to that
repository; a *target*'s files are in its `targets/<target>/`
(`easipos` or `testeasipos`, chosen with `--target` or
`EASIPOS_TARGET`), and 9.0's source is `EASIPOS_SRC`
(`../easipos-9.0/EasiPOS`). easipos-transpiled's README says how the
stages fit together, and [Tests](#tests) above how the suite and the
runtime harness work.

### The check and its stages (easipos-transpiled `scripts/`)

| Script | What it does | Reads → writes | When |
|---|---|---|---|
| `check.py` | The complete check: each target's scan → gen → audit → build, the C# TestEasiPos and its component scenarios, the signatures and the merge, then Harbour's hbmk2 of easiutil, easipos and testeasipos (EasiPOS's `mk2.ps1`), unresolved, and Harbour's TestEasiPos and scenarios; one results line per stage and what moved since the last check (the changed `.cs` files, `dynamic`, the audit categories, the transpiler binary). `--quick`: a warm scan, `gen_cs.py --changed`, no audit, baseline or scenarios | the stages below → `notes/check/<lane>-<stage>.log`; the baseline in a target's `notes/check/last/` and `prev/` | before every commit; `--quick` between edits |
| `scan.py` | The `-GF` walk over a target's corpus, repeated until `reftab.tab` stops changing, after regenerating the file-lists, the defines and the ORM models. Exit 1 on any warning or failure: the CI gate. `--warm` keeps the reftab | the `.hbp` files and their `.prg` → `reftab.tab`, `file-lists/`, `cs/defines/`, `fieldtypes.tsv`, `cs/orm/`, `notes/scan/warnings.txt`, `failures.txt` | check stage |
| `gen_cs.py` | Reconciles the target's reftab with the other target's (`--reconcile`), then `-GS` per file; refuses while the scan log is not empty. `--changed` regenerates only what changed | `reftab.tab` and the other target's, the defines map, `fieldtypes.tsv`, `shimtypes.tab` → `reftab.gen.tab`, `cs/<lib>/*.cs`, `notes/gen/` | check stage |
| `audit.py` | The type-debt leaderboard: a `-GF` pass with the audit sink, the reftab's slot categories, NAME-DYNAMIC and RET-DYNAMIC from the emitted C#, and `tools/verify-atref.py`'s two categories. Never gates | the converged reftab, the `.prg`, `cs/` → `notes/type-audit.tsv`, `type-audit-summary.txt`, `atref-mismatches.txt` | check stage, after gen |
| `build.py` | `merge_cs.py`, `gen_stubs.py`, then `dotnet build -c Release` of the target's project in the one tree `src/`, its own bin/obj wiped first so every warning is reported. `--fast` skips the stubs and the wipe, `--clean` rebuilds the referenced projects too | `src/` → `src/bin/<project>/`, `notes/build.log` | check stage |
| `merge_cs.py` | Writes `src/` from both targets' `cs/`: a file both emit alike once, one they emit differently once with the test build's differences under `#if TESTX`, every merged file checked by resolving it both ways | both targets' `cs/` → `src/**/*.cs`, `src/<target>.files.props` | check stage, and called by build.py |
| `check_signatures.py` | A routine both builds define must be declared alike in their C#, defaults included: the test build's stand-ins and the routines both compile from one file | both targets' `cs/` → report | check stage |
| `run_unit.py` | Runs TestEasiPos from a run folder laid out as CI's: the C# build (`--config`) or Harbour's (`--harbour`); `--scenarios` the component scenarios; `--test Suite[:Test]` one suite or test | the built program, the EasiPOS root's `*.pem`, `*.dbf` and `easipos/test`, the fixture databases → `targets/testeasipos/run/` or `run-harbour/`, `notes/unit*.log`, `notes/scenarios*.log` | check stage; one test while working on it |
| `audit/unresolved.py` | The names a target calls that nothing in it defines, the check Harbour's linker cannot make, over all eleven targets; exit 1 on a name new since `--save` | the targets' symbol tables (`harbour -gc`, recompiling only what changed) → `notes/audit/unresolved-base.tsv` (`--save`) | check stage; `--save` before deleting a function |
| `buildall.py` | scan → gen → build for one target, stopping at the first failure | — | a fresh clone's bootstrap |
| `transpile_common.py` | Not run: the module every stage imports, with the targets, the paths, the environment overrides and the one transpiler invocation | — | — |

#### check.py's sixteen stages

In the order the summary lists them. Each stage writes its output to
easipos-transpiled's `notes/check/<lane>-<stage>.log`, and the summary
gives its exit code, its time and the results line it prints, never a
tail. `--quick` runs the test build's C# lane and the Harbour lane,
changes the three marked rows and leaves out the audits and the
scenarios; `--skip` and `--only` choose lanes.

| Stage | What it runs | Passes when | Results line |
|---|---|---|---|
| easipos scan | `scan.py all --target easipos` (`--warm` with `--quick`), beside testeasipos's scan | no file fails and none warns: every warning gates | `Scan results: 647 passed, 0 failed, 0 warnings (4 passes)` |
| easipos gen | `gen_cs.py all --target easipos` (`--changed` with `--quick`), once both targets are scanned, since it reconciles with the other's reftab; three batches side by side | every file emitted without a failure or warning, and no W0045 from the reconcile | `Codegen results: 647 passed, 0 failed, 0 warnings` |
| easipos audit | `audit.py --target easipos` (not with `--quick`), three batches side by side, each on a copy of the reftab | it ran: the totals never gate, they are compared with the last check's | `TOTAL 1307` |
| easipos build | `build.py --target easipos`: the merge, the stub report, `dotnet build -c Release` of `src/easipos.csproj` with its assembly deleted, the referenced projects not checked when nothing under them changed | 0 errors; warnings are reported, not gated | `0 errors, 3 warnings, 00:00:29.91` (and the top error codes when there are any) |
| testeasipos scan | as easipos's, `--target testeasipos` | as easipos's | `Scan results: 658 passed, …` |
| testeasipos gen | as easipos's | as easipos's | `Codegen results: 658 passed, …` |
| testeasipos audit | as easipos's | as easipos's | `TOTAL 1337` |
| testeasipos build | `build.py --target testeasipos`: `src/testeasipos.csproj` | as easipos's | `0 errors, 2 warnings, …` |
| testeasipos unit | `run_unit.py`: the C# TestEasiPos, `--unit --no-input --no-nav-uierror`, in `targets/testeasipos/run/` | every unit test passes (the program's ErrorLevel; 124 when the timeout ends it) | `Summary: 121 passed in 3.502s` |
| testeasipos scenarios | `run_unit.py --scenarios`, three shards side by side, beside the Harbour lane (not with `--quick`); needs the fixture databases | every component scenario passes; a `Failed:` line names each that does not | `Scenarios: 139 run, 139 passed, 0 failed (3 shards)` |
| targets signatures | `check_signatures.py`, when both targets ran and both gens passed | every routine both builds define is declared alike in their C#, defaults included | `Signatures: 4024 routines both builds define (3981 from the same file, 43 stand-ins), 0 declared differently` |
| targets merge | `merge_cs.py`: both targets' `cs/` into `src/` | every file merges (one that does not is named, exit 1) | `Merge: 1101 files into src/: 839 identical, 37 merged …; 674 written, 2 removed` |
| harbour hbmk2 | EasiPOS's `mk2.ps1 easiutil.hbp easipos.hbp testeasipos.hbp` (hbmk2 with mkall's environment; not mkall) | hbmk2 builds all three | `easipos.exe and testeasipos.exe linked by this run`, `no exe linked by this run`, or `mk2: FAILED …` |
| harbour unresolved | `audit/unresolved.py` over all eleven targets' symbol tables, recompiling only what changed | no name is newly unresolved since its last `--save` | `NEWLY UNRESOLVED: 0, 0 resolved` |
| harbour unit | `run_unit.py --harbour`: Harbour's testeasipos.exe in `targets/testeasipos/run-harbour/` | as the C# unit run | `Summary: 121 passed in 1.17s` |
| harbour scenarios | `run_unit.py --harbour --scenarios`, three shards (not with `--quick`) | as the C# scenarios | `Scenarios: 139 run, 139 passed, 0 failed (3 shards)` |

A target's gen runs only when its scan passed, its audit only when its
gen did, and its build only when all three did; testeasipos's unit run
needs its build. The Harbour lane stops at its first failure, the other
lanes still run, and a stage that did not run is `not run` in the
summary and fails the check. When a target's scan, gen, audit and build
pass, its emitted C#, reftab and audit are kept in
`targets/<target>/notes/check/last/` (the one before in `prev/`), and
the summary ends with what moved since then: the changed `.cs` files,
`dynamic`, the audit categories, and whether the transpiler binary
changed. `check: PASSED, 16 stages in 7m53s` is the last line of a full
check that passed.

### What the stages call

| Script | What it does | Reads → writes | When |
|---|---|---|---|
| `gen_filelists.py` | A target's file-lists from its `.hbp` files, the one definition of its corpus | `easipos.hbp` or `testeasipos.hbp`, `easiutil.hbp` → `file-lists/<lib>.txt`, `all.txt` | called by scan.py |
| `gen_fieldtypes.py` | The ORM map, each def class's accessors with their C# types, from the def files' field arrays and accessor hashes; `--emit-models` writes the models | `filedefinitions/*def.prg`, `cs/defines/` → `fieldtypes.tsv`, `cs/orm/*.cs`, `notes/fieldtypes-report.txt` | called by scan.py |
| `tools/gendefines.py` | Literal `#define`s of the headers and the `.prg` files as `<Name>Const` classes, and the defines map the transpiler reads | the `.ch` and `.prg` files → `<Name>Const.cs`, `defines_map.txt` | called by scan.py and by runsuite.py's gen |
| `tools/filter_w0022.py` | Drops from a warning log the W0022s the converged reftab shows were transient (no `C` flag) | `warnings.txt`, `reftab.tab` → `warnings.txt` | called by scan.py and gen_cs.py |
| `tools/verify-atref.py` | `/*@*/` parameter annotations against the reftab's W and R flags: ANNOTATED-NOT-ASSIGNED, OUTPARAM-UNANNOTATED | the `.prg`, `reftab.tab` → `notes/atref-mismatches.txt`, rows appended to `type-audit.tsv` | called by audit.py |
| `gen_stubs.py` | What the emitted C# calls on HbRuntime and on the libraries, each name implemented, stub or missing | every target's `cs/`, HbRuntime's and the libraries' sources → `notes/hbruntime.txt`, a target's `notes/libraries.txt` | called by build.py (not `--fast`) |

### On demand (easipos-transpiled `scripts/`)

| Script | What it does | Reads → writes | When |
|---|---|---|---|
| `gen_library_stubs.py` | Rewrites each contrib library's `<Class>.Stubs.cs` from the emitted call shapes of every generated target, creating a missing project | every target's `cs/`, `libraries/<lib>/<Class>.cs` → `libraries/<lib>/<Class>.Stubs.cs` here | after gen, when a library call fails the build as CS0117 |
| `gen_native_stubs.py` | The same for EasiPOS's own C functions (`HB_FUNC` in BEGINDUMP sections and in the linked `.c` files), in EasiPosNative | the `.prg` and `.c` files, every target's `cs/`, `native/<source>.cs` → `native/<source>.Stubs.cs` | after gen, when a C function's call fails as CS0103 |
| `gen_connector_table.py` | Builds each COM connector's .NET DLL and runs `tools/netsurface` over them: the classes, methods and `out` parameters the transpiler types a connector variable with | `connectors.txt`, the connector projects → `connectortypes.tab` (`--extern=`) | when `connectors.txt` or a connector's public methods change, then a full check |
| `filename_casing.py` | The file stems `filename_casing.txt` has no spelling for, each with a proposal; exit 1 when one is missing | every target's corpus and headers, `filename_casing.txt` → report | after adding a `.prg` or `.ch` file |
| `run_pos.py` | Runs the C# EasiPos.exe against a real POS from a folder of its own and leaves it running; reports its output, what it added to TRACE.ATL and, with `--log-exceptions`, every distinct exception (`tools/exceptionlog`) | the Release build, `C:\EASIPOS` → `C:\EASIPOS\CS`, `targets/easipos/notes/pos/` | trying the product by hand |
| `member-types.py` | Per-member naming proposals in the `i` convention from the audit's MEMBER-TYPE and MEMBER-DIV rows | a target's `notes/type-audit.tsv` → report | analysis, before a member rename |
| `dead-funcs.py` | Functions the reftab never sees called, and files whose every function is so: a lead, not a delete list | `reftab.tab`, the `.prg` → report (`--output`) | analysis |

### Rewrites of 9.0's source (easipos-transpiled `scripts/`)

| Script | What it does | Reads → writes | When |
|---|---|---|---|
| `line_views.py` | A branch that tests `E:nType == KIND` on a sale-buffer line gets the typed view `oKindTranLine := E` and reads E through it; refused where lines may move | the named `.prg` → the same (`--apply`) | rewrite (plan C11) |
| `line_builders.py` | A builder fills the line `IncBuffIdx()` returns through a view | the named `.prg` → the same | rewrite (C11) |
| `split_conditions.py` | Splits an IF so its condition reads the line through a view | the named `.prg` → the same | rewrite (C11) |
| `rename_members.py` | A class's whole-number members to their `i` names, receiver by receiver, every product's source read | every `.prg` and `.ch` under EasiPOS, the reftab, `src/` → the `.prg` | rewrite (C4), name by name |
| `rename_locals.py` | Whole-number locals and parameters to their `i` names, routine by routine, from the audit's ORM-NARROW rows or named sites | `type-audit.tsv`, the `.prg` → the `.prg` | rewrite (C5); goes when C5 is done |
| `sweep_defs.py` | Declares the def files' field rows, index lists, accessor hashes and factories | `filedefinitions/*.prg` → the same | rewrite (C16); goes when its first pass is done |
| `audit/prune.py` | Deletes the functions `intersect.py` found dead in every product | `notes/audit/dead-intersected.tsv`, the `.prg` → the `.prg` | rewrite, after an `unresolved.py --save` |

### Analyses (easipos-transpiled `scripts/`)

| Script | What it does | Reads → writes | When |
|---|---|---|---|
| `line_census.py` | Every member access off a sale-buffer line, typed or not, by where it sits | the product corpus → `notes/line-sites.tsv` | analysis (C11) |
| `buffer_safe.py` | Whether a routine inserts or deletes buffer lines through its calls, N levels down: the lead for `--trust` | `easipos/`, `shared/`, `easiutil/` → report | analysis (C11) |
| `stale_views.py` | A view read after a call that may move lines | `easipos/`, `shared/` → report | after a C11 rewrite |
| `shadowed_views.py` | A view read after an inner block gave its name another line | `easipos/`, `shared/` → report | after a C11 rewrite |
| `view_flow.py` | Not run: the block-structured flow stale_views.py and shadowed_views.py walk | — | — |
| `audit/reach.py` | Module-level reachability of one target from its entry point, from Harbour's symbol tables | the target's sources → `notes/audit/unreached-<target>.txt` | analysis |
| `audit/fnreach.py` | Function-level reachability, statics resolved per module | the target's sources → `notes/audit/dead-<target>.tsv` | analysis, before intersect.py |
| `audit/intersect.py` | The functions dead in every product that compiles them, vetted against every build's symbol tables | `notes/audit/dead-*.tsv` → `notes/audit/dead-intersected.tsv` | analysis, before prune.py |
| `audit/matrix.py` | Which targets reach each module, so where a file belongs (`shared/`, `sharedboh/`, `easipos/`); no answer when a target fails to compile | every target's sources → `notes/audit/usage-matrix.tsv` | analysis, after a prune or a move |
| `audit/audit_common.py` | Not run: the reachability tools' compiling (`harbour -gc`, `HARBOUR_BIN`, incremental) and walking | — | — |
| `audit/table_types.py` | Every C# variable named `o…Table` or typed as a table model, grouped; exit 1 for a "table" holding something else | `src/` → report | analysis |
| `audit/table_names.py` | Each `ConstructORMTable()` variable not named for its table, with the name the rule asks for | the `.prg`, `fieldtypes.tsv` → report | analysis |
| `audit/changed_routines.py` | The routines a branch changed, from git, with their added lines | git, 9.0's `.prg` → `notes/coverage/changed_routines.tsv` | before coverage.py |
| `audit/coverage.py` | What a coverage build of testeasipos reached, against the changed routines | `easipos/test/coverage.c`'s output, `changed_routines.tsv` → `notes/coverage/report.txt`, `changed_run.tsv`, `changed_not_run.tsv` | analysis, after a coverage run |
| `audit/scenario_stats.py` | The component scenarios' steps, assertions, PLUs, and the fixed functions pressed and never pressed | the scenario JSON, `testbuttons.json`, `fixedbuttons.json` → report | analysis |
| `audit/key_reach.py` | Which function keys and ECRTran() handlers the scenarios reach | `fixedarr.prg`, `function.ch`, `ecrtran.prg`, the scenarios → report | analysis |

### The transpiler's own (harbour-core `src/transpiler/`)

| Script | What it does | Reads → writes | When |
|---|---|---|---|
| `tests/runtests.bat` → `tests/runsuite.py` | The suite: gen, prg, cs, run ([Tests](#tests)) | `tests/test*.prg` → `csout/`, `defines/` (tracked), `prgexe/`, `csexe/`, `hbreftab.tab` | after a change to the transpiler or HbRuntime |
| `tests/errors/run.py` | The negative tests: each file reports its warning or error, and its quiet lines nothing | `tests/errors/*.prg` → report | with the suite |
| `rtltest/runrtl.bat` → `rtltest/runrtl.py` | HbRuntime against Harbour's own RTL tests, assertion by assertion ([the runtime library](#the-runtime-library--rtltest)) | `generated/`, `rulings.tsv` → `hbref/` (tracked), `status.tsv`, `work/` | after a change to HbRuntime |
| `rtltest/extract.py` | hbtest's `rt_*.prg` and `own/own_*.prg` as test programs, every assertion given its disposition | `utils/hbtest/`, `own/`, `rulings.tsv`, easipos-transpiled's `notes/hbruntime.txt` → `generated/`, `manifest.tsv` | when hbtest, `own/` or the application's calls change |
| `tools/genfunctab.py` | `hbfuncs.tab`: HbRuntime's functions and the return types in Harbour's doc blocks | `HbRuntime/*.cs`, `doc/`, `contrib/`, `src/rtl` and the rest → `hbfuncs.tab` | after a function is added to HbRuntime |
| `tools/test_gendefines.py` | gendefines.py's tests of its `#define` value reading | — | called first by runsuite.py's gen |
| `tools/netsurface/` | .NET assemblies' classes and methods as an `--extern=` table | the DLLs → the table | called by gen_connector_table.py |
| `tools/exceptionlog/` | A startup hook that logs every distinct exception of a transpiled program with its stack | — → the `EXCEPTIONLOG` file | called by run_pos.py `--log-exceptions` |
| `build.bat`, `build.sh` | Build the transpiler: MSVC on Windows (x86 by default; `HB_ARCH=arm64`, `HB_LIBDIR`, `HB_OUT` for the native ARM64 binary, after harbour-core's `call-win-make-arm64.bat`), clang on macOS and Linux | the sources, Harbour's libraries → `bin/hbtranspiler[.exe]` | after a change to the transpiler's C |
| `libraries/hbsqlit3/native/build.bat` | SQLite3 Multiple Ciphers, the amalgamation Harbour's hbsqlit3 uses, as a DLL for HbSqlit3 | `contrib/3rd/sqlite3/sqlite3.c` → `native/<arch>/sqlite3mc.dll` | once per machine and architecture |

---

## Unsupported constructs

Some Harbour constructs have no clean C# equivalent. Rather than emit
comments that break downstream syntax, the transpiler emits a `W0016`
warning to stderr and substitutes an `HbRuntime.MacroStub` placeholder
so the `.cs` stays parseable (`MacroStub` is typed `dynamic`, so it
works on either side of an assignment — `default` cannot be an lvalue).

Codegen does **not** hard-fail: the placeholder is dropped in place and
the rest of the file's functions and classes are still emitted, so
downstream callers keep compiling. (Historically these raised
`HB_COMP_ERR_SYNTAX` and the pipeline skipped the whole file, which
dropped real files from the easipos build and cascaded into CS0103s at
every caller.) Executing a placeholder path at runtime will misbehave,
but these constructs usually live in rarely-taken branches. The
warning is what the negative tests assert:

| Construct                    | Example                                          |
|------------------------------|--------------------------------------------------|
| Workarea ALIAS               | `Flags->( dbGoTop() )`, `x := Flags->( eof() )`  |
| Macro substitution           | `&name`, `&( cExpr )` — bare macro (an `obj:&(name)` *member* macro is supported, see test42) |
| Comma operator (expression)  | `IF (a, b) > 0` — multi-element list in expr pos |

Argument lists (`Foo(a, b)`), array literals (`{ a, b }`), and hash
literals (`{ a => b, c => d }`) are not affected — those are
`HB_ET_ARGLIST`, not `HB_ET_LIST`.

## Contrib libraries

Harbour ships its standard library as core (`include/*.hbx`) and
everything else as contrib libraries (`contrib/<lib>/<lib>.hbx`:
hbwin, hbsqlit3, hbcurl, hbhpdf, …). The C# the transpiler emits keeps
that split:

| Harbour call                   | Listed by                         | C#                                     |
|--------------------------------|-----------------------------------|----------------------------------------|
| `Upper(c)`                     | core — `include/harbour.hbx`      | `Upper(c)`                   |
| `wapi_Sleep(n)`                | hbwin — `contrib/hbwin/hbwin.hbx` | `HbWin.wapi_Sleep(n)`                  |
| `sqlite3_bind_int64(p, 1, n)`  | hbsqlit3                          | `HbSqlit3.sqlite3_bind_int64(p, 1, n)` |

- **The class is named after the library's directory**: first letter
  upper-cased, and the letter after a leading `hb` too — hbwin →
  `HbWin`, hbsqlit3 → `HbSqlit3`, xhb → `Xhb` (`hb_csLibraryClass`).
- **One project per library** under `libraries/<lib>/`: `<Class>.csproj`,
  `<Class>.cs` with the real implementations, and `<Class>.Stubs.cs` —
  a `NotImplementedException` stub for every other function the
  application calls — both halves `public static partial class <Class>`,
  independent of HbRuntime. hbwin and xhb were seeded on 2026-09-16 with
  what HbRuntime.cs used to carry for contrib (`libraries/hbwin`: the
  four `wapi_*` functions — `wapi_Sleep` is real, the message box pair
  and `wapi_OutputDebugString` are console stand-ins still to do;
  `libraries/xhb`: `TOleAuto`); on 2026-09-17 every library easipos
  calls got its project, stubbed.
- **The stubs are written from the application's calls** by
  easipos-transpiled's `scripts/gen_library_stubs.py`: it creates a
  missing project, subtracts what `<Class>.cs` implements and rewrites
  `<Class>.Stubs.cs`. They sit in the library's own source, so each
  library's to-do list is its stubs file. A call to a function no stub
  covers still fails the application's build (CS0117) until the script
  is rerun, and an application that does not reference a library fails
  at every call to it (CS0103). Core names keep their stubs in the
  application instead (`gen_stubs.py`), because HbRuntime is compiled
  into it as source.
- **hbsqlit3 is real** (2026-09-26): the 18 functions EasiPOS calls, ports
  of `contrib/hbsqlit3/core.c` over the SQLite Harbour's hbsqlit3 links,
  SQLite3 Multiple Ciphers (`contrib/3rd/sqlite3/sqlite3.c`, 2.3.3). It is
  built from that same amalgamation with `sqlite3.hbp`'s flags into
  `libraries/hbsqlit3/native/<x86|x64|arm64>/sqlite3mc.dll` by
  `native/build.bat` (the DLLs are not committed: run it once; the project
  stops the build with a message while one is missing), copied to
  `native/<arch>/` beside the program and loaded for the process's
  architecture. So an EasiPOS database keyed with `PRAGMA key` opens as it
  does under 9.0, with the default cipher, ChaCha20-Poly1305. A database is
  a `SafeHandle` the collector closes, a statement one its owner finalizes;
  HbRuntime counts any `SafeHandle` as a pointer (`ValType()` "P"). Text
  crosses as the string's bytes (HbBytes: UTF-8, and what was stored
  that is not UTF-8 as it was), a failed open or prepare is NIL (the sockets' ruling), a dead handle the
  argument error.
- **xhb's `hb_regexReplace()`** (2026-09-26, `libraries/xhb`): every match
  replaced by the text as it stands, as `contrib/xhb/regexrpl.prg` does
  over `hb_regexAll()`; EasiPOS turns index expressions into SQL with it.
- **Core wins a name both list** (`hb_FEof` is in core and in hbmisc).
  The loader's old duplicate rule, "later load wins", depended on an
  unstable sort.
- **The test suite** compiles every `libraries/<lib>/` source into its
  runtime assembly, so any test can call any library (test106).
- **A library cannot use HbRuntime yet.** HbRuntime is compiled into
  the application as source — the generated core stubs are a `partial`
  of it — so there is no assembly to reference. The first library that
  needs a runtime helper will have to settle that.

---

## Embedding C# — `#pragma BEGINCSHARP`

Some Harbour code can never become C# by translation — the
`__objGetValueList` / `HB_OO_DATA_*` reflection in posclass.prg, a
runtime metaclass — and the same source must keep compiling under
stock Harbour for 9.0. So a `.prg` can carry the C# itself:

```harbour
CLASS Torch
   VAR nWatts INIT 60
#ifndef __HB_TRANSPILER__
   METHOD Glow()
#endif
ENDCLASS

#ifdef __HB_TRANSPILER__
#pragma BEGINCSHARP
public partial class Torch
{
    public string Glow() => "torch:" + nWatts;
}

public static partial class Program
{
    public static string FilamentRate(decimal n) => n > 50 ? "bright" : "dim";
}
#pragma ENDCSHARP
#else
METHOD Glow() CLASS Torch
RETURN "torch:" + LTrim( Str( ::nWatts ) )

FUNCTION FilamentRate( nWatts )
RETURN IIf( nWatts > 50, "bright", "dim" )
#endif
```

- **The block is a raw stream.** The vendored preprocessor captures
  it the way `#pragma BEGINDUMP` captures inline C — nothing inside
  is lexed as Harbour — and hands it to the transpiler on its own
  callback, so it can never be confused with the C dumps some files
  carry. The C# emitter writes it out verbatim at namespace level,
  before the file's classes, in source order. Leading whitespace is
  kept as written.
- **Guard it.** `#ifdef __HB_TRANSPILER__` is the contract: the
  transpiler's preprocessor defines that symbol, stock Harbour's does
  not, and a stock preprocessor does not open a dump inside a false
  conditional — verified against harbour 3.2 — so 9.0 never sees the
  block. The `#else` branch carries the Harbour version. Declare the
  Harbour-only METHOD inside the same kind of guard in the CLASS
  block, as above, or the transpiler emits an empty stub for it.
- **Two kinds, told apart by what they hold.** C# allows only type
  declarations at namespace level and none inside a method, so the
  text decides — position cannot, because Harbour has no end of
  routine: a block after a routine's last statement is "inside" it
  until the next routine begins. A block that opens with a type
  declaration (past comments, attributes and modifiers: `class`,
  `struct`, `interface`, `enum`, `record`, `delegate`, `namespace`),
  or holds nothing but comments, is **file scope**: appended beside
  the CLASS nodes whatever routine the parser is in, flushed at
  namespace level — placement in the `.prg` is free. Any other block
  inside a routine is **statements**: it lands in the block the
  parser is filling, where it stands — an IF's body, a method body —
  and is written there, its common indentation replaced by the
  body's (test107). That is how a routine carries its Harbour and
  its C# side by side, one guarded stretch at a time:

  ```harbour
  METHOD SetValues( aFieldValues ) CLASS POSStatus
  #ifndef __HB_TRANSPILER__
     ...                                  // 9.0 keeps running this
  #else
  #pragma BEGINCSHARP
     throw new NotImplementedException("POSStatus:SetValues");
  #pragma ENDCSHARP
  #endif
  RETURN Self
  ```

  The block sees the method's emitted C# names — members bare,
  parameters and locals as declared. One ending in `return …;` or
  `throw …;` never falls through, so the RETURN Harbour needs after
  the guard is left out of the C# rather than earn CS0162.
- **A class a block extends is emitted `partial`.** The emitter
  looks for `partial class <Name>` in the file's blocks and marks
  exactly those classes — no other class changes, and a C# reader
  never wonders where the other part is. So `partial class Torch {
  … }` adds members to a class the file declares, `public static
  partial class Program { … }` adds free functions Harbour code calls
  as it calls any function (`Program` is partial already), and a
  block may declare whole classes of its own. A block extends
  classes of its own file only. Only `using` directives cannot appear (they must head the
  file) — qualify fully, or rely on what the file already imports
  (`System`, `System.Collections.Generic`, `HbRuntime`, `Program`).
- **What the type system sees.** Nothing. A member or function added
  in a block has no reftab row: a send to it emits as a plain member
  call that compiles because the partial class supplies it, a free
  call emits bare and C# resolves it against `Program`, and none of
  its parameters are refined, by-ref-marked or arity-checked (W0018
  is silent for them). Keep such members simple at the boundary.

[test105.prg](tests/test105.prg) is the shape above, plus a second
block placed inside a function to show it is hoisted.

---

## Codeblock parameters — a delegate where the callers agree

A `b` local made from a block literal is a `Func<…>` in C#. A `b`
parameter is one too when every caller passes a block of one shape:
- **The signature** of a literal is `BLOCK<P1,…|R>`: each parameter's
  type by its name, the result LOGICAL for a comparison or a logical
  operator. A literal with a parameter whose name says nothing, or whose
  result is not known to be a logical, has none (hb_astBlockLiteralSig).
- **A variable carries** the signature of the one literal it is given;
  a parameter's variable carries its slot's.
- **The call gives it to the slot** (hb_refTabRefineParamType): a
  block's slot takes the first caller's signature, and a caller whose
  block has another, or none (a literal of another result, a variable
  given several blocks, a function's result), leaves it a plain block
  for good: a `Func<bool>` given a block that answers a number would
  throw where Harbour runs. The caller's own block parameter that no
  pass has typed or frozen yet changes nothing, and a value of no known
  type (an `x` name) is converted at run time, as an untyped argument to
  a class parameter is. A parameter its own routine assigns (a DEFAULT)
  or takes by reference stays a plain block.
- **The emitter** types such a parameter `Func<P…, bool>` and passes a
  literal of that very delegate as it is; any other block goes through
  HbRuntime's `BlockAs<T>()`, which gives the block itself when it is a
  T, NIL as NIL, and otherwise a delegate of the parameter's shape that
  calls it as Eval() does.
Eval() of the parameter is unchanged. test182.

## Hidden text — `#pragma TEXTHIDDEN`

Harbour keeps the string literals written between `#pragma
TEXTHIDDEN=1` and `#pragma TEXTHIDDEN=0` out of the executable's
readable text. The C# does the same: a literal of a statement made
while the pragma is on is emitted as its bytes, each XORed with a value
that changes along the string, in a call that turns them back
(`HbHiddenText(new byte[] { … })`, HbRuntime.Bytes.cs), so the text is
in no string table of the assembly. A string `#define` that a .prg
names inside such a region is hidden too: gendefines.py writes it into
its const class as `public static readonly string` with the same
encoding in place of `public const string`, and its uses are unchanged.
This is the obfuscation Harbour's is, against a dump of the strings,
not against someone reading the code. test181.

## Defines map

`--defines-map=<path>` tells the emitter to rewrite bare identifier
references to qualified `<Name>Const` class members, tells the type
inferencer what type a `#define` reference carries, and gives a
whole-number define's value, for a `#define` subscript on a record. The
path points at a five-column TSV:

```
NAME<TAB>ClassName<TAB>[OwnerBasename]<TAB>type<TAB>[value]
FD_FNAME     OpenFileConst   ``     long     2
RGBMAX       ColorsConst     ``     decimal
LOCAL_FLAG   MyPrgPrgConst   myprg  long     1
```

- **value** is a whole-number define's digits (2026-10-16): what a
  `#define` subscript on a record stands for, so `aDef[ FD_FIELD_INFO ]`
  is the third field (hb_astConstIndex, hb_defineMapLookupValue). Empty
  for any other define. A file's own `#define` lines serve the same
  purpose without the map.

- **type** is the C# type of the emitted `const`: any integer-valued
  define is `long` (enum-like ids, flags, bit masks — cast-free at
  subscripts and `HASHN` keys), a fractional one `decimal`, and
  string defines are omitted from the column. Inference reads it, so a
  `#define`-vs-member type disagreement surfaces as W0022/W0024
  instead of a downstream CS error. See [test82.prg](tests/test82.prg).

- An **empty owner** means the define is header-origin and visible
  everywhere.
- A **non-empty owner** means the define is the file-local version
  shadowing the global — only references inside that basename's
  emission use the shadow.

The per-source `<Name>Const.cs` files and `defines_map.txt` are
produced by [`tools/gendefines.py`](tools/gendefines.py) from any
number of `--include-dir` and `--src-dir` paths, and of `--header`
files: the Harbour and contrib headers a `--preload-list` loads
(error.ch, hbsocket.ch, hbcurl.ch …), which an application's pipeline
passes so their constants have a class and a type too
(`ErrorConst.EG_OPEN`, `HbcurlConst.HB_CURLOPT_URL`). The preload then
leaves a define the map knows unexpanded, so it reaches the emitter as
a name rather than a bare number; only one defined outside any
conditional but the include guard, since gendefines keeps a
conditional define's first branch and the preprocessor picks the right
one (test47).

The module state lives in [`hbdefinemap.c`](hbdefinemap.c) /
[`include/hbdefinemap.h`](../../include/hbdefinemap.h). `gencsharp.c`
calls `hb_defineMapSetCurrentFile(basename)` at the top of each file's
emission so file-local shadows take effect; it's reset to `NULL` at
the end.

**Inline / CLASS VAR INIT translator.** `CLASS VAR foo INIT expr` and
INLINE method bodies emit through `hb_csTranslateInline`, which walks
identifiers as raw text rather than through the AST emit path. That
translator now runs each identifier through `hb_defineMapLookupCanon`
after `hb_funcTabPrefix` returns NULL — so a header `#define
PANELSIGNON 1` referenced by `VAR nCurrentPanel INIT PANELSIGNON`
resolves to `PanelsConst.PANELSIGNON` instead of a bare
`PANELSIGNON` identifier the file's `using static`s don't cover
(CS0103). Harbour built-ins still take precedence — the map only
fires when the identifier isn't a known function. See
[test73.prg](tests/test73.prg).

A codeblock initialiser is the one INIT form the text translator does
not handle: `VAR bFilter AS CODEBLOCK INIT { || .t. }` used to lower
`.t.` and pass the braces through verbatim — `{ || true }`, a CS1525
parse error that masked every semantic error in the build behind "1
error". The emitter now parses the codeblock, takes the arity from its
parameter list, runs the body through the INLINE translator with those
parameters declared, and emits the same explicit `Func<>` cast the AST
emitter uses for `HB_ET_CODEBLOCK` (C# cannot infer a delegate type
for a lambda assigned to a `dynamic` field).

## Preprocessor conditionals

In transpiler mode the preprocessor registers none of the file's own
`#define`s (they are captured for the emitter, which writes the names)
and opens none of its `#include`s, so on its own it would take every name
they define for undefined, where Harbour knows them, and keep the other
branch of a `#ifdef`. It answers `#ifdef`, `#ifndef` and `defined()` as
Harbour does instead (`ppcomp.c`, `hb_compCondDefined()`):

- a name the preprocessor has no `#define` for goes to a callback the
  vendored `ppcore.c` calls (`hb_pp_setCondDefFunc()`), only where the
  answer decides the code (not inside a branch already off);
- the file's captured `#define`, `#undef` and `#include` lines are kept
  in order, and replayed on the first such question into a second
  preprocessor state that opens includes (`hb_pp_readRulesBuffer()`), so
  each header is read as Harbour reads it, its own conditionals included
  (a header's question about a `-D` flag or std.ch's names goes back to
  the compile's preprocessor);
- most questions are about names nothing defines (debug switches), so a
  name that neither the file nor any header it includes (nested, any
  branch) could define is answered undefined without the replay. The
  headers' names are read once per process, and where each `#include`
  resolves is cached, which keeps the scan at its old speed;
- a header the transpiler cannot find (not on its include path) leaves a
  question open: W0042 at the question, which takes the name for
  undefined. An application gives the transpiler every directory its
  build finds headers in.

Only the answers change: the names a header defines still reach the
emitter through the defines map, and a `#if` that uses a value (`#if X >
1`) is the preprocessor's error as before. See
[test143.prg](tests/test143.prg) and `tests/errors/cond_unread.prg`.

---

## Limitations and future work

- **Cross-file duplicate procedures** — when two `.prg` files each
  define a procedure with the same name, they collide under the merged
  `public static partial class Program` (CS0111). Harbour's linker
  picks one; the transpiler currently emits both. (File-scoped
  STATIC functions no longer collide — they are keyed and emitted
  per-file; this is only about same-named *public* procedures.)
- **Multiple inheritance** — Harbour doesn't really support it
  either; the transpiler doesn't try.
- **`-GF` must be looped to convergence** on a real codebase (see
  [Whole-codebase workflow](#whole-codebase-workflow)); the transpiler
  itself runs one pass per invocation and leaves the loop to the
  driver.
- **`INLINE` method bodies are translated textually**
  (`hb_csTranslateInline`). A subscript is rebased there as in a
  method body (test123) — hash or array decided from the index (a
  string, a `c` name) and the receiver's name, as `HB_ET_ARRAYAT`
  decides — but the translator sees no types beyond names, so an
  INLINE body that needs more than a name to decide belongs in a
  METHOD. (A codeblock `CLASS VAR` INIT is parsed; see
  [Defines map](#defines-map).)
- **NIL tests on value slots that are not declared defaults** still
  emit dead code. A `DEFAULT` nested inside an `IF` is conditional and
  is left as written (12 sites in easipos — hoist it in source where
  that is equivalent). A hand-written "was it passed?" test on a
  value-typed name (`IF lJnlStatus != NIL` — ~50 sites) is dead the
  other way round: `DevStatus()` with no arguments reaches
  `SetJnlOn(false)`, and the accessor idiom `IF lOK != NIL ;
  slFiscalOK := lOK ; ENDIF ; RETURN slFiscalOK` turns every read into
  a write of `false`. Those need a per-site source decision (split
  getter/setter, `x` prefix, or drop the test), not an emitter rule.
- **HbRuntime widening for nilable types** — only `Str()` / `ToString()`
  currently accept `decimal?`. Other helpers (`Len`, `Val`, etc.) will
  need similar widening as real-world code hits them.
- **PCODE generator** — still allocated alongside the AST. Removing
  it is mostly a cleanup of `harbour.yyc` grammar actions, no
  functional change.
- **`W0022` warnings don't print the source line** — the warning
  carries the filename and line number, but triage would be faster
  if the offending source line were printed under it.
- **TIMESTAMP arithmetic is not rewritten** — `DateTime` has `-` (a
  `TimeSpan`) where Harbour has fractional days; no corpus site, so
  nothing is emitted for it yet (the DATE rewrites are in test101).
- **An `ACCESS` whose body is a METHOD definition stays an
  auto-property** — only INLINE bodies are emitted as real accessors
  (test99).
- **`hbClass()` runtime metaclasses** (ormsql's `ConstructTableInstance`)
  compile against a `NotImplemented` stub for `HBClass`; the metaclass
  is the C# ORM rewrite's business, not the transpiler's — or a
  `#pragma BEGINCSHARP` block's, now that the source can carry C#.
- **C# blocks are file-scope only** and invisible to the reftab — see
  [Embedding C#](#embedding-c--pragma-begincsharp).

---

## Files NOT to edit by hand

| File                      | Source of truth                                |
|---------------------------|------------------------------------------------|
| `harboury.c`, `harboury.h`| `harbour.yyc` (run `cp harbour.yyc harboury.c` after editing) |
| `hbfuncs.tab`             | `tools/genfunctab.py`                           |
| `hbreftab.tab`            | `bin/hbtranspiler -GF`                          |
| `tests/csout/`, `tests/defines/` | runsuite.py's `gen` stage — reference outputs, regenerated and diffed, never edited |

---

## Build requirements

- macOS / Linux: `clang` (`build.sh` is hardcoded to it; gcc would
  also work with minor edits).
- Windows: Visual Studio's MSVC via `build.bat`, linking against the
  libs `call-win-make.bat` produces (or `call-win-make-arm64.bat` for a
  native ARM64 binary — contribs off, no `install`; the transpiler
  links straight out of `lib/win/msvcarm64` and the pipeline needs
  only architecture-independent contrib headers). `build.bat` keeps
  x86 as its default rather than detecting the host, because
  `PROCESSOR_ARCHITECTURE` reports `AMD64` inside an emulated shell.
  The *driver pipeline* in easipos-transpiled is pure Python and runs
  on either platform given a binary.
- Optional: `dotnet` SDK (the test runners target `net10.0`) for the
  C# stages.
- Optional: Python 3 for `runsuite.py`, `tools/gendefines.py` and
  regenerating `hbfuncs.tab` (`py` on Windows — the `python` shim
  there is a Store alias).
- Optional: a stock Harbour install, whose `hbmk2` (via `HB_INSTALL`)
  `runtests.bat` and `rtltest/runrtl.bat` build with.
