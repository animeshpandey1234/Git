# mygit — a minimal Git built from scratch in C++

A single-binary reimplementation of core **Git plumbing**, written in C++17 with
only the standard library, **zlib** (compression) and **OpenSSL libcrypto**
(SHA-1). No Git library is linked. Objects are produced byte-for-byte identically
to real Git, so their SHA-1 hashes match — verified against the `git` CLI.

## Build

```sh
make
```

The `Makefile` links `-lz -lcrypto` and auto-detects Homebrew's keg-only OpenSSL
on macOS. To override the OpenSSL location:

```sh
make OPENSSL_PREFIX=/path/to/openssl
```

## Commands

| Command | Description |
|---|---|
| `mygit init` | Create `.git/` (`objects/`, `refs/`, `HEAD` → `ref: refs/heads/main`). |
| `mygit hash-object [-w] <file>` | Hash a file as a blob; `-w` writes it to the object store. Prints the 40-char hex SHA. |
| `mygit cat-file -p <sha>` | Decompress and pretty-print an object (blob, tree, or commit). |
| `mygit ls-tree [--name-only] <tree_sha>` | List a tree's entries, parsing its binary format. |
| `mygit write-tree` | Recursively snapshot the working directory into tree objects; print the root tree SHA. |
| `mygit commit-tree <tree> [-p <parent>] -m <msg>` | Create a commit object; print its SHA. |

## How it works (the plumbing)

- **Object store** — every object is stored as `"<type> <size>\0<payload>"`,
  zlib-deflated, named by the SHA-1 of that uncompressed buffer. The name splits
  into `.git/objects/<first 2 hex>/<remaining 38 hex>`.
- **Binary-safe** — all content is handled as `std::string` (never a C-string),
  so embedded NUL bytes survive. Headers and tree entries are parsed by byte
  offset.
- **Trees** — entries are `"<mode> <name>\0<raw 20-byte SHA>"` concatenated, with
  no separators. Entries are sorted by name with directories compared as if they
  ended in `/` (exactly as Git does) so tree hashes match.
- **Modes** — `100644` (file), `100755` (executable), `120000` (symlink),
  `40000` (directory).
- **Commits** — `tree`, optional `parent` lines, `author`/`committer` lines
  (`name <email> <unix-seconds> <±HHMM>`), a blank line, then the message.

## Reproducibility / compatibility check

`hash-object`, `write-tree`, and `commit-tree` produce the same hashes as real
Git. Identity and timestamps come from the usual environment variables
(`GIT_AUTHOR_NAME`, `GIT_AUTHOR_EMAIL`, `GIT_AUTHOR_DATE` in `"<epoch> <±HHMM>"`
form); setting them lets a commit be reproduced exactly:

```sh
export GIT_AUTHOR_NAME=Tester GIT_AUTHOR_EMAIL=t@example.com
export GIT_AUTHOR_DATE="1700000000 +0000"
mygit commit-tree "$(mygit write-tree)" -m "init commit"   # == git's output
```
