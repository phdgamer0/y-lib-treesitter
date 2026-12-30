# TreeSitter: tree-sitter for y--

Incremental parsing with [tree-sitter](https://tree-sitter.github.io/) 0.25 or newer: load a grammar, parse text into a syntax tree, walk it, and search it with queries.

Install: `yenv install treesitter`. Needs the tree-sitter library with headers and PCRE2 (`tree-sitter` + `pcre2` on Arch, `libtree-sitter-dev` + `libpcre2-dev` on Debian/Ubuntu, `tree-sitter-devel` + `pcre2-devel` on Fedora, `tree-sitter` + `pcre2` with brew) and the grammars you want to use: they are separate packages (`tree-sitter-c`, `tree-sitter-lua`, ... or `libtree-sitter-<name>.so` files you built). Grammars are found like any shared library. On Windows nothing is installed first: the build fetches and links tree-sitter 0.27.3 and PCRE2 10.50, and a grammar is a `libtree-sitter-<name>.dll` that you build yourself, in the working folder or on `PATH`.

- **Language** `TreeSitter.Language("c")` loads `libtree-sitter-c.so`; `Language("/path/to/grammar.so")` loads a file (its name is read from the file name, or pass it: `Language(path, "name")`; the symbol is `tree_sitter_<name>`, `-` becomes `_`). `Language.available()` lists the installed ones. A missing grammar raises `FileNotFoundError`, a missing symbol or an ABI version tree-sitter cannot read raises `ValueError` naming the versions. **Loading a grammar library runs its code**: load only libraries you trust. `name() abi_version() symbol_count() symbol_name(id) symbol_id(name, named) symbol_type(id) field_names() node_kinds()`.
- **Parser** `TreeSitter.Parser(lang)`: `parse(text) -> Tree`, `reparse(tree, start_byte, old_end_byte, new_text) -> Tree` (edits a copy of the tree and parses again, reusing what did not change; the old tree stays valid; `new.changed_ranges()` lists the changed byte ranges). `TreeSitter.parse("c", text)` does both in one call.
- **Tree**: `root_node() text() sexp() has_error() language() walk()` and the text helpers below. Text with errors does not raise: look for `has_error()`, `is_error()` and `is_missing()` nodes.
- **Node**: `type() is_named() is_missing() is_extra() is_error() has_error() text() sexp()`, positions `start_byte() end_byte() start_row() start_column() end_row() end_column() start_point() end_point()`, navigation `child(i) named_child(i) children() named_children() child_count() child_by_field(name) children_by_field(name) field_name_of_child(i) parent() next_sibling() prev_sibling() next_named_sibling() prev_named_sibling() descendant_for_byte_range(s, e) descendant_for_point_range(...) descendants()`, `equals(other)`, `walk()`.
- **TreeCursor** (`tree.walk()`, `node.walk()`): `node() field_name() depth() goto_first_child() goto_last_child() goto_next_sibling() goto_previous_sibling() goto_parent() reset(node)`; it walks without making a Node per step.
- **Query** `TreeSitter.Query(lang, source)`: `captures(node, start_byte?, end_byte?) -> list[Capture]` (document order), `matches(node, ...) -> list[Match]`, `pattern_count() capture_names()`. A `Capture` has `name() node() text() index()`; a `Match` has `pattern() captures() capture(name) has_capture(name) require_capture(name) nodes(name)`. The text predicates the C library leaves to bindings work: `#eq?` (a string or another capture), `#match?` (PCRE2, UTF-8), `#any-of?`, their `not-` forms, and `any-` forms (`#any-eq?`, `#any-match?`) for quantified captures. Put predicates inside the pattern: `((identifier) @i (#eq? @i "x"))`. `#set!` style directives are accepted and ignored; any other predicate raises `ValueError` when the query is built. A query error raises `ValueError` with the line, the column and the text of the line.

## Bytes, not characters

tree-sitter counts **UTF-8 bytes**: `start_byte()`, `end_byte()` and every column are byte offsets. `node.text()` and `tree.slice(start_byte, end_byte)` cut correctly (a boundary inside a multi-byte character raises `ValueError`); do not index a y-- string with a byte offset when the text is not ASCII. To convert: `tree.char_offset(byte)` (characters before a byte offset), `tree.byte_offset(chars)`, `tree.char_column(row, byte_column)`.

## Objects and lifetimes

A Node keeps its Tree alive, a Tree its Language, a Parser and a Query their Language, a Capture and a Match their Tree. `close()` on an object releases that object's own handle only (later calls on it raise `ValueError: <Class> is closed`); the memory goes when the last object using it goes. Nothing here is thread-safe.

## Strict programs

Strict programs can import it (`ylib.json` carries every signature) and build natively with `ymm -t`. A strict native program cannot hold a variable of type `Node | None` (the strict backend refuses a library class in a union today), so each such result has a plain twin: `has_field(name)` / `require_field(name)` (beside `child_by_field`), `has_parent()` / `require_parent()` (beside `parent()`), `has_capture(name)` / `require_capture(name)` (beside `Match.capture`); walk siblings with a `TreeCursor`. `tests/vmonly/strict_unions.ymm` uses the union forms on the VM.

```ymm
import TreeSitter

define function main(): {
    let c = TreeSitter.Language("c")
    let tree = TreeSitter.Parser(c).parse("int add(int a, int b) { return a + b; }\n")
    let q = TreeSitter.Query(c, "(function_definition declarator: (function_declarator declarator: (identifier) @name))")
    println(tree.root_node().named_child(0).child_by_field("body").text())
    println([x.text() for x in q.captures(tree.root_node())])
}
```

Prints `{ return a + b; }` and `["add"]`.

Limits: a text over 2 GiB is refused (tree-sitter offsets are 32 bit); included ranges (injections), parse timeouts and `#set!` properties are not exposed yet.

Tests: `bash ../y-lib-kit/libtest.sh . ../y---lang` (`tests/abi.ymm` compiles a fake grammar with the C compiler to test the ABI error). On Windows the build of the library also builds the grammars the tests load (c, lua, markdown, markdown-inline) when `YLIB_TEST_GRAMMARS` is ON or the variable `CI` is set; the tests find them in their working folder. They also pass under AddressSanitizer.

## Code of other projects

On Windows the DLL contains these projects, linked statically. On Linux and macOS it links the tree-sitter and PCRE2 libraries of the system and contains none.

- tree-sitter 0.27.3. MIT licence: [LICENSE](https://github.com/tree-sitter/tree-sitter/blob/v0.27.3/LICENSE).
- PCRE2 10.50. BSD-3-Clause with the PCRE2 exception for binary redistribution: [LICENCE.md](https://github.com/PCRE2Project/pcre2/blob/pcre2-10.50/LICENCE.md).

CMake downloads both from their releases and checks their SHA-256.

When the tests are built on Windows (a CI machine, or `-DYLIB_TEST_GRAMMARS=ON`), CMake also builds the grammars tree-sitter-c 0.24.1, tree-sitter-lua 0.5.0 and tree-sitter-markdown 0.5.3 as separate DLLs in `tests/`. They are not part of the library. All three are under the MIT licence: [c](https://github.com/tree-sitter/tree-sitter-c/blob/v0.24.1/LICENSE), [lua](https://github.com/tree-sitter-grammars/tree-sitter-lua/blob/v0.5.0/LICENSE.md), [markdown](https://github.com/tree-sitter-grammars/tree-sitter-markdown/blob/v0.5.3/LICENSE).
