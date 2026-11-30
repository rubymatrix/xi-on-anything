# Code style

C follows the [Linux kernel coding style][kernel]. Python follows the
[Google Python style guide][google]. Read both once; this page lists what
matters most here and where we differ.

`tools/lint.py` checks every change (see [Linting](#linting)).

[kernel]: https://www.kernel.org/doc/html/latest/process/coding-style.html
[google]: https://google.github.io/styleguide/pyguide.html

## Writing

These rules cover every piece of text in the project: comments,
docstrings, docs, READMEs, agent skills, commit messages, pull requests,
and log and UI messages. People read it, so write for people.

- Plain English. Short sentences, simple words, one idea per sentence.
- Say it once. Do not over-explain, repeat a point in other words, or
  explain what the reader can already see.
- No walls of text. Keep paragraphs to a few lines. When a block grows
  long, cut it, or split it into a list or a section with a heading.
- Lead with what the reader needs. Background comes after, if at all.
- No filler ("note that", "basically", "in order to", "it is worth
  noting"), no hedging, no jargon chains.
- Cut until removing more would lose a fact.

## Comments

Comments are for people reading the code later. Write them so a new
contributor understands the code faster than without them.

**Write a comment when:**

- A file, module or subsystem needs a short map: what it is for, what
  calls it, what it calls. This is the most useful comment we have.
- The reason for the code is not visible in the code: a game quirk, a
  platform bug, a retail address, a protocol detail, an ordering rule.
- A function's contract is not obvious from its name and types: who owns
  the memory, what a return value means, which thread may call it.

**Do not write a comment when:**

- The code already says it. `i++; /* next item */` adds nothing.
- It narrates the change: "now uses X", "fixed the bug where", "was Y
  before", "as requested". That belongs in the commit message.
- It restates the function name, or lists every parameter with no new
  information.
- It hedges or speculates: "probably", "might be needed", "just in case".
  Find out, or leave a `TODO(name):` with the open question.
- It is commented-out code. Delete it; git keeps it.

**How to write one:**

- Plain English, short sentences, simple words. One idea per sentence.
- Say what and why, not how. If you need to explain how, the code is
  probably too clever: simplify it first.
- Put the comment above the function or block, not at the end of each
  line. End-of-line comments are fine for struct fields and enum values.
- Keep it true. When you change code, fix or delete its comment.
- C uses `/* */`. Multi-line comments put `/*` and `*/` on their own lines:

```c
/*
 * Guest memory must stay below 4 GB because the game stores pointers
 * in 32-bit fields. Allocate it here, never with malloc().
 */
```

Bad:

```c
/* Check if the pointer is null and return early if it is (defensive). */
if (!p)
	return;
/* Loop over every item in the list and process each one in turn. */
for (i = 0; i < n; i++)
	process(items[i]);
```

Good: no comments. The code says it.

## C

The kernel guide in short. Anything not listed here, follow the guide.

- Tabs for indentation, 8 columns wide. Lines up to 80 columns; go past
  only when breaking would hurt readability (long strings, tables).
- Opening brace on the same line, except for functions, where it goes on
  its own line. No braces around a single statement, unless the other
  branch of the `if` has them.
- One space after keywords (`if (`, `for (`, `while (`, `switch (`), none
  after function names (`foo(x)`). `*` sits with the name: `char *p`.
- Names are `lower_case`. Globals and functions get a descriptive prefix
  for their subsystem (`gfx_`, `vfs_`, `gwin_`). Locals are short.
- Functions do one thing and fit on a screen or two. Use `goto` to a
  single cleanup label when a function has several exits that free things.
- No new `typedef` for structs or pointers. Use `struct foo`.
- Macros that act like functions are `static inline` functions instead.
  Macros with several statements use `do { } while (0)`.

### Where we differ from the kernel

- Names fixed by an outside API keep their spelling: Win32 shims
  (`CreateFileA`), Direct3D 8 (`IDirect3DDevice8`), SDL, Vulkan, Metal.
- We use `<stdint.h>` types (`uint32_t`), not `u32`.
- C++, Objective-C and Objective-C++ files (Xbox app, Metal, ImGui glue)
  use the same layout through `.clang-format`, without the C-only checks.
- `third_party/` and `generated/` are never reformatted.

### Existing code

All C was reformatted to this layout in one commit, listed in
`.git-blame-ignore-revs`. Run this once so `git blame` skips it:

```bash
git config blame.ignoreRevsFile .git-blame-ignore-revs
```

The reformat fixed layout only. Older code still breaks other rules
(typedefs, long comments, spacing in expressions), so the linter checks
only the lines you change. Fix the rest as you touch it, and keep pure
clean-ups in their own commit.

Files written by generators are listed in `.clang-format-ignore`. They
are not linted; change the generator instead.

## Python

The Google guide in short:

- 4-space indent, 80 columns.
- Every module starts with a docstring: one line saying what it is for,
  then a short paragraph if the module needs a map.
- Public functions get a docstring when the name and arguments do not say
  it all. Use `Args:`, `Returns:` and `Raises:` sections when they help.
- `snake_case` for functions and variables, `CapWords` for classes,
  `CAPS` for module constants.
- Import modules, not names (`import os`, then `os.path.join`).
- No mutable default arguments. No bare `except:`.
- Scripts guard their entry point with `if __name__ == '__main__':`.

## Structure

- One job per file. A file's top comment says what that job is.
- Headers declare the interface and say briefly what each piece does.
  Implementation notes stay in the `.c` file.
- Keep platform code under `platforms/<port>/`. Shared code does not
  `#ifdef` on a platform when a small hook would do.
- Delete dead code. Do not leave unused functions "for later".

## Linting

```bash
python3 tools/lint.py --setup
```

installs pinned clang-format and pylint into `build/lint/` and downloads
the kernel's `checkpatch.pl` (checksum verified). Then:

```bash
python3 tools/lint.py
```

checks your changes against `origin/main`, committed and uncommitted. It
reports only problems on lines you added or changed.

- `--base REF` compares against another branch.
- `--all` checks whole files instead of changed lines.
- `--fix` lets clang-format rewrite the changed lines in place.
- Paths limit the check to those files or folders.

CI runs the same check on every pull request.

## Commit messages

Short and to the point. A commit message is not a book.

- Subject: one line, under about 60 characters, in plain words. Say what
  the change does: "Fix sun shadows flickering on Metal".
- Body: only when the reason is not obvious. A few lines at most.
- Do not list the files you touched or restate the diff.

## Pull requests

GitHub fills new pull requests from
[.github/pull_request_template.md](../.github/pull_request_template.md):
why, what changed, risk, testing. The comment rules above apply to the
description too. Keep it short, and report only what you checked.

- **Title:** say in plain words what the PR fixes or adds, as a user
  would see it. Write "Fix OpenGL linker error on Windows", not
  "fix(build): link plat_win.c into gfxtest-gl". No type prefixes.
- **Captures:** a fix shows the problem before and after. Use
  screenshots or video for anything visible, and log or terminal output
  for the rest. Put them in the Testing section.
