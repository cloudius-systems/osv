# The compiled LC_COLLATE format, as OSv reads it

Copyright (C) 2026 Greg Burd.  BSD-3-Clause.

This describes the LC_COLLATE category that glibc's `localedef` writes, as far as OSv uses it:
`libc/locale/locale-data.cc` validates it (`collate_tables()`, `collate_check`) and
`libc/locale/collate.cc` collates with it (strcoll, strxfrm, wcscoll, wcsxfrm and their `_l` forms).
It was learned from the bytes of the files `localedef` writes and from the answers of glibc's functions,
with the probes in `collate/`; no glibc source was read.  "Measured" below means a rule found that way
(glibc 2.41, x86_64).

## 1. The category file

Like every category, the file is a word `magic` (`0x20051014 ^ 3` for LC_COLLATE), a word `nstrings`,
and `nstrings` words of offsets from the start of the file, one per item.  Words are host-endian.  OSv
needs at least 19 items, glibc's minimum.  The items OSv reads (item numbers as in glibc's
`_NL_COLLATE_*` names):

| item | name | what |
|---|---|---|
| 0 | NRULES | a word: the number of levels, 0 to 32.  0 (a locale compiled from C) means byte order for strcoll/strxfrm and code point order for the wide forms, and no other item is read. |
| 1 | RULESETS | NRULES rule bytes per section (section 3) |
| 2 | TABLEMB | 256 int32 values, one per first byte (section 2) |
| 3 | WEIGHTMB | the narrow weight records (section 3) |
| 4 | EXTRAMB | the narrow lists (section 2) |
| 5 | INDIRECTMB | the narrow range entries (section 2) |
| 9 | TABLEWC | a 3-level table of int32 values by code point (section 2) |
| 10 | WEIGHTWC | the wide weight records |
| 11 | EXTRAWC | the wide lists |
| 12 | INDIRECTWC | the wide range entries |
| 18 | CODESET | the codeset name; only UTF-8 locales load |

Items 2, 4, 5 and 9 to 12 must start at a multiple of 4, and the file itself at a multiple of 4 in
memory.

## 2. From a string to elements

A string is split into elements: a character, a multi-character contraction (cs_CZ's "ch"), or an
invalid byte.  Each element has a weight index.

The narrow lookup reads `TABLEMB[s[0]]`.  A value `v >= 0` is the weight index of a one-byte element.  A
negative value is a list at `EXTRAMB + (-v)` (a multiple of 4).  The wide lookup is the same with the
TABLEWC entry for `s[0]` and the list at `EXTRAWC + 4 * (-v)`.  A code point that has no TABLEWC entry
has weight index 0.

A list is a sequence of entries, each:

- an int32 `i`;
- a length `len`: one byte (narrow) or a word (wide);
- if `i >= 0`: `len` units (bytes, or words), the rest of a contraction after `s[0]`.  If the string
  continues with them, the element is `1 + len` units long with weight index `i`;
- if `i < 0`: a range, two sequences "from" and "to" of `len` units each (`len` at least 1), equal in
  every unit but the last.  The string matches if it continues with the first `len - 1` units and then a unit `u` between the
  two last units, inclusive.  The element is `1 + len` units long, and its weight index is the INDIRECT
  word at entry `-i + (u - from[len - 1])`.

Narrow entries start at multiples of 4 from EXTRAMB (padding follows the units); wide ones are whole
words.  Entries are tried in order.  The last entry of every list has `i >= 0` and `len` 0, so it always
matches, and the list ends at the first such entry: the first unit alone is the element.  No unit in a list is 0, so a comparison never runs past
the terminator of the string.

## 3. Weights and rules

A weight index is a 24-bit offset and an 8-bit section: `offset = idx & 0xffffff`, `section = idx >> 24`.

The weight record is at `WEIGHTMB + offset` (narrow) or `WEIGHTWC + 4 * offset` (wide).  It holds one
weight sequence per level, in level order: a length (a byte, or a word) and that many units (bytes, or
words).  A length of 0 means the element is ignorable at that level.

The rules of an element at level `l` are the byte `RULESETS[section * NRULES + l]`, a set of bits: bit
value 2 means `backward` (without it the level is forward), and bit value 4 means `position`.  A level can be
both (6).

## 4. Validation (locale-data.cc)

Before any lookup, OSv follows every path one can take: each TABLEMB value, each TABLEWC entry (and
weight index 0), each list to its closing entry, each range's INDIRECT entries, and each weight index's
record and rule bytes.  Every offset must stay within the file, every list must end within it in the
always-matching entry, no list unit may be 0, a range's two sequences must differ only in the last unit
(and "to"'s last unit must not be below "from"'s), and every INDIRECT value must be a valid weight
index.  NRULES above 32 is refused (localedef writes at most 32, measured).  The work is
capped at 8 million steps (localedef's files need under a million).  The 3-level TABLEWC is checked like
an LC_CTYPE table, with that check's own bound of 4 million level-2 entries.  So collate.cc reads the tables with no checks of its own.

## 5. strxfrm (and wcsxfrm)

For each level in order (levels after the first preceded by a unit 1), the units of the elements'
weight sequences at that level, in this order:

- Elements whose rule at this level is forward are emitted in string order.
- A maximal run of consecutive elements whose rule is backward is emitted in reverse order.  At a
  position level (see below), a backward run that reaches the end of a string of fewer than 4096 elements
  leaves out its last element (measured; with 4096 or more glibc keeps it).
- Position: a level is a position level if the first element's rule at that level has `position`.  Then
  before each element's weights comes a count of the ignorable elements since the last element that had
  weights, plus one.  The narrow form writes the count as UTF-8, with glibc's 5- and 6-byte forms above
  0x1fffff (measured), capped at 0x7fffffff; the wide form writes it as one word.  Ignorable elements
  write nothing else.

A last level that wrote nothing loses its separator, unless the separator is all the result has
(measured).  The empty string transforms to nothing.  The result is NUL-terminated when it fits; the
return value is its length without the terminator.

## 6. strcoll (and wcscoll)

strcoll compares the same per-level unit streams, level by level, unit by unit, and the first difference
decides; a stream that ends first is smaller.  Three things differ from comparing two strxfrm results,
and OSv keeps them all, so that its strcoll orders exactly as glibc's (it decides index order in
PostgreSQL):

- The empty string is smaller than any other, even one of ignorable characters only (measured).
- Both strings follow the position rule of the first element of the first string (measured).
- A backward run of two or more elements with an element after it leaves out its second-to-last element
  (measured).  The strxfrm rule about a run at the end of a string does not apply.

So, as in glibc, `strcmp()` of two strxfrm results can disagree with strcoll.  When the position rule of
a level differs between sections, glibc's strcoll is not antisymmetric; no shipped locale does that, and
OSv's strcoll is not guaranteed to match glibc's there (`make-custom-locales.sh` builds one, `mx`).

## 7. Memory

collate.cc finds each string's elements once, into a buffer: on the stack when the strings (the two
strings together for strcoll, the one for strxfrm) are at most 4096 units (bytes for the narrow forms,
wide characters for the wide ones), otherwise one `malloc()`.  If that fails, it finds the elements again each time it needs one (correct, slower).
