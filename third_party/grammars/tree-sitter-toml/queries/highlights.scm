; NotePad-LiteIDE TOML 1.0 highlight query (九次审查 T1.1 / TOML-R9-01 / RAC-62).
;
; `@property` must be attached to the KEY node itself (bare_key / dotted_key /
; quoted_key), never to the outer `(pair)`: the old query painted the whole
; `key = value` pair (including `=` and every value) as Property and the range
; overlay then hid the real lexical colour of the value.
;
; For `dotted_key` the whole node is captured: the node is left-recursive
; (`dotted_key (dotted_key ...) (bare_key)`) so matching only a direct child
; bare_key left `a`/`b` in `a.b.c = 1` stale. Capturing the outermost
; dotted_key paints every segment (and the dots) with the same Property style.
; Inline-table pairs (`{ foo-bar = 1 }`) are `pair` nodes too, so they are
; covered by the same rules.

; Keys -----------------------------------------------------------------------
(pair (bare_key) @property)
(pair (dotted_key) @property)
(pair (quoted_key) @property)

; Table / array-of-table headers: the section style is unified with
; resources/syntaxes/toml.syntax.json (`type`), and quoted keys inside a header
; are header text, not string literals (TOML-R9-01 / BR-71).
(table (bare_key) @type)
(table (dotted_key) @type)
(table (quoted_key) @type)
(table_array_element (bare_key) @type)
(table_array_element (dotted_key) @type)
(table_array_element (quoted_key) @type)

; Literals -------------------------------------------------------------------
(boolean) @boolean

(comment) @comment

(string) @string
(string (escape_sequence) @string.escape)
(quoted_key (escape_sequence) @string.escape)

[
  (integer)
  (float)
] @number

[
  (offset_date_time)
  (local_date_time)
  (local_date)
  (local_time)
] @string.special

; Punctuation ----------------------------------------------------------------
[
  "."
  ","
] @punctuation.delimiter

"=" @operator

[
  "["
  "]"
  "[["
  "]]"
  "{"
  "}"
] @punctuation.bracket
