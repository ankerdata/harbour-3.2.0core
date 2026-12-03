#!/usr/bin/env python3
"""
Generate per-source-file C# const classes from Harbour `#define` directives.

The transpiler emits source-level `#define`s directly into the generated
C# (as consts at file scope). But header `#define`s living in .ch files
aren't expanded by the transpiler's preprocessor (which runs with
setNoInclude so header text doesn't flow into the parser). This tool
fills that gap for literal-valued defines — enough to cover the large
majority of real-world headers that consist of flag/enum-style constants.

## Output

  - One `<Name>Const.cs` per source file that contributes at least one
    used literal define. Class naming disambiguates .ch/.prg collisions:
        rmcomm.ch   → public static class RmcommConst
        deadbill.prg → public static class DeadbillPrgConst

  - A `defines_map.txt` sibling. One `NAME<TAB>ClassName<TAB>Owner<TAB>
    Type<TAB>Value` line per used define. Owner is empty for header-origin
    defines (globally visible). Owner is the .prg basename for defines
    harvested from a .prg — those shadow the global map *only* when
    compiling that file. Value is a whole-number define's digits, what a
    `#define` subscript on a record stands for (the transpiler's plan
    C12); empty for any other.

## Scoping rules

Header-origin defines are global: any .prg that references the name gets
qualified against the header's class. Prg-origin defines are strictly
file-local — Harbour preprocessor semantics. The transpiler reads the
map and for the file it is compiling:

  - If a local row matches (Owner == current file, Name == ref) →
    qualify as `OwnerClass.NAME` and skip inline PPDEFINE emission.
  - Else if a global row matches → qualify as `HeaderClass.NAME`.
  - Else → emit bare (locals outside their owning file stay bare).

## What's recognized for `#define NAME VALUE`

  - Numeric literals: `1`, `-3`, `0xFF`, `1.5`
  - String literals: `"foo"`
  - Harbour boolean literals: `.T.` / `.F.`
  - Pure numeric expressions of literals: `(256 * 8) - 1`
  - `chr(N) [+ chr(N)]...` sequences, and `hb_BChar(N)` as `chr(N)` — common
    for binary magic values
  - Trailing `//` / `&&` Harbour-style comments are stripped

## Skipped

  - Macro-like: `#define FOO(x) ...`
  - Values that reference other identifiers or call functions other
    than `chr()`

## CLI

    python3 gendefines.py \\
        --include-dir /path/to/include [--include-dir ...] \\
        [--header     /path/to/harbour/include/error.ch ...] \\
        --src-dir     /path/to/src [--src-dir ...] \\
        --output-dir  /path/to/Defines \\
        [--class-suffix Const]

`--include-dir` is walked recursively for `*.ch`. `--src-dir` is walked
recursively for `*.ch` and `*.prg` — any .prg is additionally used for
usage filtering (only defines whose name appears as a token in some .prg
are emitted).
"""
from __future__ import annotations

import argparse
import ast
import os
import re
import sys
from typing import Dict, Iterable, List, Optional, Set, Tuple

# ---------------------------------------------------------------------------
# Parsers
# ---------------------------------------------------------------------------

DEF_RE   = re.compile(r'^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s+(.+?)\s*$')
# Function-like macro: `NAME(` with NO whitespace — that distinguishes
# it from `#define NAME (expr)` which is an expression-valued constant
# (parens around an expression are common to avoid operator-precedence
# surprises at substitution sites).
MACRO_RE = re.compile(r'^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\(')

NUM_RE      = re.compile(r'^-?(?:0x[0-9a-fA-F]+|\d+(?:\.\d+)?)$')
STR_RE      = re.compile(r'^"(.*)"$')
EXPR_RE     = re.compile(r'^[\s\d.()+\-*/%xA-Fa-f]+$')
CHR_CALL_RE = re.compile(r'^\s*(chr|hb_bchar)\s*\(\s*(\d+)\s*\)\s*$', re.IGNORECASE)
SPACE_RE    = re.compile(r'^\s*space\s*\(\s*(\d+)\s*\)\s*$', re.IGNORECASE)
REPL_RE     = re.compile(
    r'^\s*replicate\s*\(\s*(?:"(.)"|chr\s*\(\s*(\d+)\s*\))\s*,\s*(\d+)\s*\)\s*$',
    re.IGNORECASE)
BOOL_RE     = re.compile(r'^\.([TtFf])\.$')


def strip_trailing_comment(v: str) -> str:
    """Strip `//`, `&&`, and `/* ... */` comments after a value, outside
    string literals. Many easipos headers annotate numeric defines with
    a block comment (`#define GENERIC_WRITE 1073741824 /* 0x40000000L */`);
    without block-comment stripping the numeric literal never matches
    NUM_RE and the define is silently dropped."""
    out = []
    in_str = False
    i = 0
    while i < len(v):
        c = v[i]
        if c == '"':
            in_str = not in_str
            out.append(c)
        elif not in_str and c == '/' and i + 1 < len(v) and v[i + 1] == '/':
            break
        elif not in_str and c == '&' and i + 1 < len(v) and v[i + 1] == '&':
            break
        elif not in_str and c == '/' and i + 1 < len(v) and v[i + 1] == '*':
            end = v.find('*/', i + 2)
            if end == -1:
                break                     # unterminated — drop the rest
            i = end + 2
            continue
        else:
            out.append(c)
        i += 1
    return ''.join(out).rstrip()


def try_chr_expr(v: str) -> Optional[str]:
    """`chr(N) [+ chr(N)]...` → concatenated string, a char to a byte.
    hb_BChar( N ) is the byte N; chr( N ) is the character N, whose bytes
    are its UTF-8 (the sources are compiled with -ku)."""
    parts = [p.strip() for p in v.split('+')]
    chars = []
    for p in parts:
        m = CHR_CALL_RE.match(p)
        if not m:
            return None
        n = int(m.group(2))
        if m.group(1).lower() == 'chr':
            chars.append(chr(n & 0xFFFF).encode('utf-8').decode('latin-1'))
        else:
            chars.append(chr(n & 0xFF))
    return ''.join(chars) if chars else None


def parse_value(raw: str) -> Optional[Tuple[str, object]]:
    """Returns ('decimal', int|float) | ('string', str) | ('bool', bool) | None."""
    v = strip_trailing_comment(raw).strip()
    if not v:
        return None

    m = BOOL_RE.match(v)
    if m:
        return ('bool', m.group(1).upper() == 'T')

    m = STR_RE.match(v)
    if m:
        return ('string', m.group(1))

    chr_val = try_chr_expr(v)
    if chr_val is not None:
        return ('string', chr_val)

    # `space(N)` → string of N spaces.
    m = SPACE_RE.match(v)
    if m:
        return ('string', ' ' * int(m.group(1)))

    # `replicate("x", N)` or `replicate(chr(N), N)` → N copies of char.
    m = REPL_RE.match(v)
    if m:
        ch = m.group(1) if m.group(1) is not None else chr(int(m.group(2)))
        return ('string', ch * int(m.group(3)))

    if NUM_RE.match(v):
        if v.lower().lstrip('-').startswith('0x'):
            return ('decimal', int(v, 16))
        if '.' in v:
            return ('decimal', float(v))
        return ('decimal', int(v))

    # Numeric arithmetic over literals. EXPR_RE filters the token set;
    # ast.parse then bounds what operations are permitted.
    if EXPR_RE.match(v):
        try:
            node = ast.parse(v, mode='eval')
            allowed = (
                ast.Expression, ast.BinOp, ast.UnaryOp, ast.Constant,
                ast.Add, ast.Sub, ast.Mult, ast.Div, ast.Mod,
                ast.USub, ast.UAdd, ast.FloorDiv, ast.Pow,
            )
            for n in ast.walk(node):
                if not isinstance(n, allowed):
                    return None
            val = eval(compile(node, '<def>', 'eval'))
            if isinstance(val, (int, float)):
                return ('decimal', val)
        except Exception:
            return None
    return None


# ---------------------------------------------------------------------------
# Class naming
# ---------------------------------------------------------------------------

_FILENAME_CASING: Dict[str, str] = {}


def load_filename_casing(path: str) -> None:
    """Populate the global stem → CamelCase map from a casing file.

    Same format consumed by the C transpiler via --filename-casing.
    Silent no-op if the path is empty / missing — the caller falls
    back to the on-disk casing.
    """
    _FILENAME_CASING.clear()
    if not path or not os.path.isfile(path):
        return
    with open(path) as f:
        for line in f:
            s = line.strip()
            if not s or s.startswith('#'):
                continue
            parts = s.split(None, 1)
            if len(parts) != 2:
                continue
            stem, canon = parts
            _FILENAME_CASING[stem.lower()] = canon


def class_name_for(source_basename: str, suffix: str) -> str:
    """Derive a C# class name from a source filename.

    `rmcomm.ch`   → `RmcommConst`           (no map entry)
    `staticmem.ch` → `StaticMemConst`       (with `staticmem StaticMem`)
    `deadbill.prg` → `DeadbillPrgConst`     (no map entry)
    `fplu.prg`    → `FPluPrgConst`          (with `fplu FPlu`)

    The `Prg` infix disambiguates the ~20 stem collisions (same-named
    .ch and .prg) in the easipos corpus.
    """
    stem, ext = os.path.splitext(os.path.basename(source_basename))
    if not stem:
        return suffix
    titled = _FILENAME_CASING.get(stem.lower(), stem[0].upper() + stem[1:])
    if ext.lower() == '.prg':
        return titled + 'Prg' + suffix
    return titled + suffix


# ---------------------------------------------------------------------------
# Walking the file tree
# ---------------------------------------------------------------------------

def walk_files(roots: Iterable[str], exts: Tuple[str, ...]) -> Iterable[str]:
    for root in roots:
        for dirpath, _, files in os.walk(root):
            for f in files:
                if f.endswith(exts):
                    yield os.path.join(dirpath, f)


# Conditional compilation. A #define in a block the build leaves out is not
# the build's: `#ifdef ZDEBUG` ... `#define MATRIXTIMEOUT 0.1` must not give
# the constant its value when nothing defines ZDEBUG. Only what is certain is
# decided: a name the build defines (--define) is defined; a name no scanned
# file defines anywhere, and that is not the compiler's own (`__...`), is
# not. Any other name, and every `#if` expression, is left undecided, and an
# undecided block is read as before: both branches, the first define wins.
COND_RE = re.compile(r'^\s*#\s*(ifdef|ifndef|if|elif|else|endif)\b\s*([A-Za-z_][A-Za-z0-9_]*)?',
                     re.IGNORECASE)
ANY_DEF_RE = re.compile(r'^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)', re.MULTILINE)

BUILD_DEFINES: Set[str] = set()     # --define
KNOWN_NAMES: Set[str] = set()       # every name some scanned file defines


def name_state(name: Optional[str]) -> Optional[bool]:
    """True: defined; False: not defined; None: not known here."""
    if not name:
        return None
    if name in BUILD_DEFINES:
        return True
    if name.startswith('__') or name in KNOWN_NAMES:
        return None
    return False


def active_lines(content: str) -> Iterable[str]:
    """The lines of `content` outside the conditional blocks the build is
    known to leave out."""
    # One entry per open block: is the branch being read left out for certain?
    # With it, what #else makes of the block: the opposite when the test was
    # decided, nothing left out when it was not.
    stack: List[List[Optional[bool]]] = []
    for line in content.splitlines():
        m = COND_RE.match(line)
        if m:
            word = m.group(1).lower()
            if word in ('ifdef', 'ifndef'):
                state = name_state(m.group(2))
                if state is not None and word == 'ifndef':
                    state = not state
                stack.append([state])
            elif word == 'if':
                stack.append([None])
            elif word == 'elif':
                if stack:
                    stack[-1][0] = None
            elif word == 'else':
                if stack and stack[-1][0] is not None:
                    stack[-1][0] = not stack[-1][0]
            elif stack:
                stack.pop()
            continue
        if any(entry[0] is False for entry in stack):
            continue
        yield line


def extract_defines(content: str) -> Dict[str, Tuple[str, object]]:
    """Parse literal #defines from a single file's text. First-wins on collisions."""
    out: Dict[str, Tuple[str, object]] = {}
    for line in active_lines(content):
        if MACRO_RE.match(line):
            continue
        m = DEF_RE.match(line)
        if not m:
            continue
        name, rawval = m.group(1), m.group(2)
        parsed = parse_value(rawval)
        if parsed is None:
            continue
        if name in out:
            continue
        out[name] = parsed
    return out


def extract_raw_defines(content: str) -> Dict[str, str]:
    """Parse every #define NAME VALUE line, return {name: raw_value}.
    Used by the cross-reference resolver — we keep unparseable values
    so a second pass can substitute identifiers and retry."""
    out: Dict[str, str] = {}
    for line in active_lines(content):
        if MACRO_RE.match(line):
            continue
        m = DEF_RE.match(line)
        if not m:
            continue
        name, rawval = m.group(1), m.group(2)
        if name in out:
            continue
        out[name] = strip_trailing_comment(rawval).strip()
    return out


# Matches an identifier `(NAME)` or bare `NAME` surrounded by non-word
# chars in an expression — lets the resolver swap in known constant
# values before re-parsing. Bare-word boundary handled via lookarounds.
IDENT_IN_EXPR_RE = re.compile(r'\b([A-Za-z_][A-Za-z0-9_]*)\b')


def resolve_cross_refs(
    raw_by_file: Dict[str, Dict[str, str]],
    already_parsed: Dict[str, Dict[str, Tuple[str, object]]]
) -> None:
    """Iteratively resolve #define expressions that reference other
    #defines (e.g. `ITEMCONSOL (NOITEMFIELDS + 1)` where NOITEMFIELDS
    is also a #define). Mutates `already_parsed` in place — newly
    resolved values land in the same per-file bucket as their raw entry.

    Algorithm: keep a global map of already-known numeric literals
    (first-wins across files, matching existing `resolve_header_globals`
    behaviour). Each iteration walks every still-unresolved raw entry
    and tries substituting every identifier reference with its known
    decimal value, then re-running `parse_value`. Stops when no new
    entry is resolved in a full pass (fixpoint) or after a generous
    iteration cap."""
    known: Dict[str, object] = {}
    for file_defs in already_parsed.values():
        for name, (kind, val) in file_defs.items():
            if kind == 'decimal' and name not in known:
                known[name] = val

    unresolved = [
        (basename, name, raw)
        for basename, defs in raw_by_file.items()
        for name, raw in defs.items()
        if name not in already_parsed.get(basename, {})
    ]

    for _ in range(8):                         # fixpoint with cap
        progressed = False
        still_unresolved = []
        for basename, name, raw in unresolved:
            # Substitute identifier references with their known decimal
            # value. Unknown identifiers are left as-is — parse_value
            # will reject anything it can't reduce to a literal.
            def sub(m):
                ident = m.group(1)
                if ident in known:
                    return str(known[ident])
                return ident
            substituted = IDENT_IN_EXPR_RE.sub(sub, raw)
            parsed = parse_value(substituted)
            if parsed is None:
                still_unresolved.append((basename, name, raw))
                continue
            already_parsed.setdefault(basename, {})[name] = parsed
            if parsed[0] == 'decimal' and name not in known:
                known[name] = parsed[1]
            progressed = True
        unresolved = still_unresolved
        if not progressed:
            break


# What a .prg writes between `#pragma TEXTHIDDEN=1` and `#pragma
# TEXTHIDDEN=0`: Harbour keeps the strings of that code out of the
# executable's readable text
HIDDEN_REGION = re.compile(
    r'^[ \t]*#pragma[ \t]+TEXTHIDDEN[ \t]*=[ \t]*1\b(.*?)'
    r'(?:^[ \t]*#pragma[ \t]+TEXTHIDDEN[ \t]*=[ \t]*0\b|\Z)',
    re.I | re.M | re.S)


def scan_all(include_dirs: Iterable[str], src_dirs: Iterable[str],
             header_files: Iterable[str] = ()
             ) -> Tuple[Dict[str, Dict[str, Tuple[str, object]]],
                        Dict[str, Dict[str, Tuple[str, object]]],
                        Set[str], Set[str]]:
    """Walk inputs. Harvest per-file defines. Collect token usage from .prg.

    Returns (header_defines, prg_defines, tokens, hidden):
      header_defines — {basename: {name: (type, value)}} for .ch inputs
      prg_defines    — {basename: {name: (type, value)}} for .prg inputs
      tokens         — identifier tokens seen anywhere in .prg sources
      hidden         — identifier tokens seen under `#pragma TEXTHIDDEN=1`
    """
    header_defines: Dict[str, Dict[str, Tuple[str, object]]] = {}
    prg_defines: Dict[str, Dict[str, Tuple[str, object]]] = {}
    tokens: Set[str] = set()
    hidden: Set[str] = set()
    # Raw (unparsed) defines per file, for cross-reference resolution
    # below. An entry like `ITEMCONSOL (NOITEMFIELDS + 1)` fails the
    # first-pass parse; the resolver then substitutes NOITEMFIELDS with
    # its known decimal value and retries.
    header_raw: Dict[str, Dict[str, str]] = {}
    prg_raw: Dict[str, Dict[str, str]] = {}

    def scan(path: str) -> None:
        try:
            # Latin-1, a char per byte: a Harbour string is bytes, and the
            # sources are not all one encoding. cs_escape_string() then
            # writes the bytes as gencsharp.c does a string literal's: text
            # where they are UTF-8, and each other byte as the char that
            # carries it.
            with open(path, encoding='latin-1') as fh:
                content = fh.read()
        except Exception as e:
            print(f"warn: {path}: {e}", file=sys.stderr)
            return
        basename = os.path.basename(path)
        is_prg = path.endswith('.prg')
        if is_prg:
            tokens.update(re.findall(r'\b[A-Za-z_][A-Za-z0-9_]{1,}\b',
                                     content))
            for m in HIDDEN_REGION.finditer(content):
                hidden.update(re.findall(r'\b[A-Za-z_][A-Za-z0-9_]{1,}\b',
                                         m.group(1)))
        defs = extract_defines(content)
        raw = extract_raw_defines(content)
        raw_bucket = (prg_raw if is_prg else header_raw).setdefault(
            basename, {})
        for n, v in raw.items():
            if n not in raw_bucket:
                raw_bucket[n] = v
        if not defs:
            return
        bucket = (prg_defines if is_prg else header_defines).setdefault(
            basename, {})
        for n, v in defs.items():
            if n not in bucket:
                bucket[n] = v

    # Before any file is read for its defines: every name some file defines,
    # which tells a name nothing defines from one this scan cannot place
    header_files = list(header_files)
    for path in (list(walk_files(include_dirs, ('.ch',))) + header_files
                 + list(walk_files(src_dirs, ('.ch', '.prg')))):
        try:
            with open(path, encoding='latin-1') as fh:
                KNOWN_NAMES.update(ANY_DEF_RE.findall(fh.read()))
        except OSError:
            pass

    for path in walk_files(include_dirs, ('.ch',)):
        scan(path)
    # Named headers after the include trees, so the program's own define
    # of a name wins over a library header's (first wins)
    for path in header_files:
        scan(path)
    for path in walk_files(src_dirs, ('.ch', '.prg')):
        scan(path)

    # Resolve cross-references: defines whose value references other
    # #defines (e.g. `ITEMCONSOL (NOITEMFIELDS + 1)`). Run once with
    # the union of header + prg raws so a prg can reference a header
    # global. Mutates header_defines/prg_defines in place.
    combined_raw = {**header_raw, **prg_raw}
    combined_parsed = {**header_defines, **prg_defines}
    resolve_cross_refs(combined_raw, combined_parsed)
    # Split back — header entries may have gained new names.
    for basename, defs in combined_parsed.items():
        if basename in header_raw:
            header_defines[basename] = defs
        else:
            prg_defines[basename] = defs
    return header_defines, prg_defines, tokens, hidden


def resolve_header_globals(header_defines: Dict[str, Dict[str, Tuple[str, object]]]
                           ) -> Tuple[Dict[str, Tuple[str, Tuple[str, object]]],
                                      List[Tuple[str, str, str,
                                                 Tuple[str, object],
                                                 Tuple[str, object]]]]:
    """{name: (header_basename, val)} — first header to declare each name wins.

    Returns (first_wins, conflicts)."""
    first: Dict[str, Tuple[str, Tuple[str, object]]] = {}
    conflicts = []
    for basename in sorted(header_defines):
        for name, val in header_defines[basename].items():
            if name not in first:
                first[name] = (basename, val)
            elif first[name][1] != val:
                conflicts.append((name, first[name][0], basename,
                                  first[name][1], val))
    return first, conflicts


# ---------------------------------------------------------------------------
# Emission
# ---------------------------------------------------------------------------

CS_CHAR_ESCAPES = {'\0': '\\0', '\a': '\\a', '\b': '\\b', '\f': '\\f', '\n': '\\n',
                   '\r': '\\r', '\t': '\\t', '\v': '\\v', '"': '\\"', '\\': '\\\\'}


def bytes_as_text(data: bytes) -> str:
    """Bytes as the transpiled program holds them (HbRuntime's HbBytes.Text):
    UTF-8 where they are UTF-8, and each other byte as the char that carries
    it, U+F780 to U+F7FF. A sequence that would decode to one of those chars
    is kept as bytes."""
    out = []
    i = 0
    while i < len(data):
        c = data[i]
        if c < 0x80:
            out.append(chr(c))
            i += 1
            continue
        more = 1 if 0xC2 <= c <= 0xDF else 2 if 0xE0 <= c <= 0xEF else 3 if 0xF0 <= c <= 0xF4 else 0
        code = c & (0x1F if more == 1 else 0x0F if more == 2 else 0x07)
        text = more > 0 and i + more < len(data)
        if text:
            for j in range(1, more + 1):
                if data[i + j] & 0xC0 != 0x80:
                    text = False
                    break
                code = (code << 6) | (data[i + j] & 0x3F)
        if text and ((more == 2 and code < 0x800) or (more == 3 and code < 0x10000) or code > 0x10FFFF
                     or 0xD800 <= code <= 0xDFFF or 0xF780 <= code <= 0xF7FF):
            text = False
        if text:
            out.append(chr(code))
            i += more + 1
        else:
            out.append(chr(0xF700 + c))
            i += 1
    return ''.join(out)


def cs_escape_string(s: str) -> str:
    """A C# literal for a Harbour string define, whose value is here a char
    to a byte. Verbatim strings preserve Harbour's no-escape semantics (double
    any `"`), so printable ASCII stays `\"..."`. Anything else is a regular
    literal: the bytes' text where they are UTF-8, and an escape for a control
    character (written raw, a line break took the line ending the file was
    written with) and for a byte that is not text."""
    if all(' ' <= ch <= '~' for ch in s):
        return '@"' + s.replace('"', '""') + '"'
    out = []
    for ch in bytes_as_text(s.encode('latin-1')):
        if ch in CS_CHAR_ESCAPES:
            out.append(CS_CHAR_ESCAPES[ch])
        elif ' ' <= ch <= '~' or (ch >= '\u00A0' and not '\uF780' <= ch <= '\uF7FF' and ord(ch) < 0x10000):
            out.append(ch)
        elif ord(ch) < 0x10000:
            out.append('\\u%04X' % ord(ch))
        else:
            out.append('\\U%08X' % ord(ch))
    return '"' + ''.join(out) + '"'


def cs_type_token(t: str, val: object) -> str:
    """The C# type for a define value: int | long | decimal | string | bool.

    The single source of truth for both the emitted `const` declaration
    and the type column in defines_map.txt, so the transpiler's inference
    (which reads the map) can never disagree with what was emitted.

    ALL integer-valued numerics are `long` — the single integral tier
    (Harbour's integral type is 64-bit; an Int32 sub-tier only
    manufactured width distinctions, and the emitter's division fix
    keeps CONST/CONST on Harbour float semantics). Fractional literals
    and values beyond Int64 stay `decimal`."""
    if t == 'string':
        return 'string'
    if t == 'bool':
        return 'bool'
    if isinstance(val, float):
        return 'decimal'
    if isinstance(val, int):
        if -9223372036854775808 <= val <= 9223372036854775807:
            return 'long'
    return 'decimal'


def value_token(t: str, val: object) -> str:
    """The map's value column: a whole-number define's digits (the
    transpiler reads a `#define` subscript on a record by it), else
    empty."""
    return str(val) if cs_type_token(t, val) == 'long' else ''


def cs_hidden_string(s: str) -> str:
    """A string as gencsharp.c writes a literal under TEXTHIDDEN: its
    bytes XORed along their length, for HbRuntime's HbHiddenText()."""
    data = s.encode('latin-1')
    body = ', '.join('0x%02X' % (b ^ ((0xA7 + i * 31) & 0xFF))
                     for i, b in enumerate(data))
    return 'HbRuntime.HbHiddenText(new byte[] { ' + body + ' })'


def emit_cs(used: Dict[str, Tuple[str, object]], class_name: str,
            source_basename: str, hidden: Set[str] = frozenset()) -> str:
    lines = [
        '// Auto-generated by src/transpiler/tools/gendefines.py',
        f'// Harvested from {source_basename}.',
        '',
        f'public static class {class_name}',
        '{',
    ]
    for name in sorted(used):
        t, val = used[name]
        tok = cs_type_token(t, val)
        if tok == 'string':
            assert isinstance(val, str)
            if name in hidden and val:
                lines.append(f'    public static readonly string {name} = {cs_hidden_string(val)};')
            else:
                lines.append(f'    public const string {name} = {cs_escape_string(val)};')
        elif tok == 'bool':
            lines.append(
                f'    public const bool {name} = {"true" if val else "false"};')
        elif tok == 'int':
            lines.append(f'    public const int {name} = {val};')
        elif tok == 'long':
            lines.append(f'    public const long {name} = {val}L;')
        elif isinstance(val, float):
            lines.append(f'    public const decimal {name} = {val}m;')
        else:
            lines.append(f'    public const decimal {name} = {val};')
    lines.append('}')
    return '\n'.join(lines) + '\n'


def write_class_files(per_file: Dict[str, Dict[str, Tuple[str, object]]],
                      tokens: Set[str], class_suffix: str,
                      output_dir: str,
                      hidden: Set[str] = frozenset()) -> Tuple[int, int]:
    """Emit one <Class>.cs per basename in per_file, filtering by tokens."""
    os.makedirs(output_dir, exist_ok=True)
    files_written = 0
    defines_emitted = 0
    for basename, defs in sorted(per_file.items()):
        used_defs = {n: v for n, v in defs.items() if n in tokens}
        if not used_defs:
            continue
        class_name = class_name_for(basename, class_suffix)
        out_path = os.path.join(output_dir, class_name + '.cs')
        with open(out_path, 'w', encoding='utf-8') as f:
            f.write(emit_cs(used_defs, class_name, basename, hidden))
        files_written += 1
        defines_emitted += len(used_defs)
    return files_written, defines_emitted


def write_map(header_first: Dict[str, Tuple[str, Tuple[str, object]]],
              prg_defines: Dict[str, Dict[str, Tuple[str, object]]],
              tokens: Set[str], class_suffix: str,
              output_dir: str) -> Tuple[int, int, str]:
    """Emit defines_map.txt (NAME<TAB>ClassName<TAB>Owner<TAB>Type<TAB>Value).

    Owner is empty for header-origin globals and `basename.prg` for
    file-local prg defines. Type is int|long|decimal|string|bool — the
    transpiler reads it to type a define reference in inference. Value is
    a whole-number define's digits (a `#define` subscript on a record),
    empty for any other. Returns (global_count, local_count, path)."""
    map_path = os.path.join(output_dir, 'defines_map.txt')
    global_lines = []
    for name in sorted(header_first):
        if name not in tokens:
            continue
        basename, (t, val) = header_first[name]
        global_lines.append(
            f'{name}\t{class_name_for(basename, class_suffix)}\t\t'
            f'{cs_type_token(t, val)}\t{value_token(t, val)}')

    local_lines = []
    for prg_basename in sorted(prg_defines):
        cls = class_name_for(prg_basename, class_suffix)
        for name in sorted(prg_defines[prg_basename]):
            if name not in tokens:
                continue
            t, val = prg_defines[prg_basename][name]
            local_lines.append(
                f'{name}\t{cls}\t{prg_basename}\t{cs_type_token(t, val)}'
                f'\t{value_token(t, val)}')

    with open(map_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(global_lines + local_lines))
        if global_lines or local_lines:
            f.write('\n')
    return len(global_lines), len(local_lines), map_path


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(
        description="Generate per-source-file C# const classes from "
                    "Harbour #define directives.")
    ap.add_argument('--include-dir', action='append', required=True,
                    help='Directory tree to walk for .ch files (repeatable)')
    ap.add_argument('--header', action='append', default=[],
                    help='A header file read as an include-dir header is '
                         '(repeatable): the Harbour and contrib headers '
                         'the transpiler preloads, whose defines it then '
                         'leaves to this map instead of expanding them')
    ap.add_argument('--src-dir', action='append', required=True,
                    help='Directory tree to walk for .prg and .ch files — '
                         'used for token-usage filtering and to harvest '
                         'defines found alongside sources (repeatable)')
    ap.add_argument('--define', action='append', default=[],
                    help='A name the build defines (its -D), repeatable: '
                         'an #ifdef of it is taken, an #ifndef left out. '
                         'A name nothing defines is the other way round')
    ap.add_argument('--output-dir', required=True,
                    help='Directory to write per-source .cs files and '
                         'defines_map.txt')
    ap.add_argument('--class-suffix', default='Const',
                    help='Suffix on class names (default: Const). .prg '
                         'classes get a `Prg` infix before this suffix.')
    ap.add_argument('--filename-casing', default=None,
                    help='Path to a stem → CamelCase map (one entry per '
                         'line, "<stem><TAB><CamelCase>"). Overrides the '
                         'default upper-first stem casing for Const '
                         'class names.  Same file consumed by the C '
                         'transpiler via --filename-casing.')
    args = ap.parse_args()

    if args.filename_casing:
        load_filename_casing(args.filename_casing)
    BUILD_DEFINES.update(d.split('=', 1)[0] for d in args.define)
    BUILD_DEFINES.add('__HB_TRANSPILER__')      # ppcomp.c defines it

    header_defines, prg_defines, tokens, hidden = scan_all(
        args.include_dir, args.src_dir, args.header)
    header_first, header_conflicts = resolve_header_globals(header_defines)

    total = (sum(len(v) for v in header_defines.values())
             + sum(len(v) for v in prg_defines.values()))
    print(f"parsed {total} literal defines from "
          f"{len(header_defines)} header(s) and "
          f"{len(prg_defines)} prg file(s)", file=sys.stderr)
    if header_conflicts:
        print(f"{len(header_conflicts)} header/header conflicts "
              f"(kept first):", file=sys.stderr)
        for name, f1, f2, v1, v2 in header_conflicts[:20]:
            print(f"  {name}: {f1}={v1!r}  vs  {f2}={v2!r}", file=sys.stderr)
        if len(header_conflicts) > 20:
            print(f"  ... and {len(header_conflicts) - 20} more",
                  file=sys.stderr)

    header_files, header_emitted = write_class_files(
        header_defines, tokens, args.class_suffix, args.output_dir, hidden)
    prg_files, prg_emitted = write_class_files(
        prg_defines, tokens, args.class_suffix, args.output_dir, hidden)
    globals_n, locals_n, map_path = write_map(
        header_first, prg_defines, tokens, args.class_suffix, args.output_dir)

    print(f"wrote {header_files} header class(es) with {header_emitted} "
          f"defines", file=sys.stderr)
    print(f"wrote {prg_files} prg class(es) with {prg_emitted} defines",
          file=sys.stderr)
    print(f"wrote {globals_n} global + {locals_n} local entries to "
          f"{map_path}", file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())
