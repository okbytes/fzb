# fzb

`fzb` is a single-file C re-cut of [fzf](https://github.com/junegunn/fzf) for
picking one line from a short list, such as git branches. It reads lines from
`stdin`, draws them inline below the prompt on `/dev/tty`, and prints the line
you pick to `stdout`. Zero flags, zero dependencies: it matches one fixed
`fzf` setup (`--no-input --reverse --height ~100% --pointer '*'`) with green for
the current line.

## Install

Without cloning (macOS or Linux with `cc`):

```sh
mkdir -p ~/.local/bin && curl -fsSL https://raw.githubusercontent.com/okbytes/fzb/main/fzb.c | cc -xc -O2 - -o ~/.local/bin/fzb
```

From a checkout (defaults to `~/.local/bin`; override with `PREFIX=/usr/local` or
`BINDIR=~/bin`):

```sh
make install
```

## Keys

| Key | Action |
| --- | --- |
| `j`, Down, alt-Down, ctrl-j, ctrl-n | next line |
| `k`, Up, alt-Up, ctrl-k, ctrl-p | previous line |
| `g`, Home | first line |
| `G`, End | last line |
| PgDn, PgUp | move a page |
| Enter | print the line and exit 0 |
| `q`, Esc, ctrl-c, ctrl-g, ctrl-q, ctrl-d | exit 130 without printing |
| ctrl-l | redraw |

Other keys do nothing. `fzb` exits `0` on selection, `1` on empty input, `2` on
errors, and `130` on abort.

## Line format

ANSI SGR color codes (`--color=always`) render in place while unsafe control
sequences are stripped. Splitting a line with NUL (`\0`, or `%00` / `%x00` in
Git formats) separates what `fzb` prints from what it draws:

| Line | Draws | Prints | Cursor |
| --- | --- | --- | --- |
| `text` | `text` | `text` | default |
| `value\0display` | `display` | `value` | default |
| `value\0\0display` | `display` | `value` | starts on this line |
| `\0display` | dim `display` | — | non-selectable header (`j`/`k` skip it) |

## Git aliases

In `~/.gitconfig`:

```ini
[alias]
    co = "!f() { \
        if [ $# -gt 0 ]; then git switch \"$@\"; return $?; fi; \
        b=$(git for-each-ref --color=always --sort=-committerdate refs/heads \
          --format='%(refname:short)%00%(align:28)%(refname:short)%(end) %(color:dim)%(committerdate:relative)%(color:reset)  %(contents:subject)' | fzb); \
        if [ -n \"$b\" ]; then git switch \"$b\"; fi; \
      }; f"
    fixup = "!c=$(git -c color.ui=always log -n 30 --format='%h%x00%C(yellow)%h%Creset %s %C(dim)(%cr)%Creset' | fzb) && git commit --fixup \"$c\""
```

## Credits

`fzb` started as a cut-down copy of [fzf](https://github.com/junegunn/fzf) by
Junegunn Choi. MIT licensed; see [LICENSE](LICENSE).
