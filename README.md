# tgit2

Manage Git repositories and linked worktrees from Tcl using libgit2.

```tcl
package require tgit2 0.5.0
tgit2::clone -depth 1 https://github.com/jerily/tgit2.git ./checkout
```

## Commands

| Command | Result |
| --- | --- |
| `tgit2::clone ?-depth count? url directory` | Checks out the default branch. The destination must be absent or empty. Omit `-depth` for full history. Shallow clones require a compatible server. |
| `tgit2::init directory` | Creates a bare repository with an empty initial commit on `main` and returns its full object ID. |
| `tgit2::worktree add repo name directory commitId` | Creates a linked checkout and its own branch at the specified commit. |
| `tgit2::worktree list repo` | Returns the names of linked worktrees. |
| `tgit2::worktree remove repo name` | Deletes a worktree created by `add`, including its uncommitted edits, registration, and private branch. |
| `tgit2::worktree prune repo name` | Removes the registration and private branch of a missing worktree. |
| `tgit2::status worktree` | Returns changed paths mapped to libgit2 `git_status_t` bitmasks. Includes untracked files. |
| `tgit2::diff worktree` | Returns the patch from HEAD through current worktree contents, including untracked files. |
| `tgit2::stage worktree paths` | Stages a Tcl list of literal worktree-relative paths. Missing tracked files are staged for deletion. |
| `tgit2::commit worktree paths message` | Stages the requested paths and commits the index. Returns the full commit ID. An unchanged tree returns its existing commit. |
| `tgit2::ref get repo refName` | Resolves a reference such as `HEAD` or `refs/heads/main` to a full object ID. |
| `tgit2::ref update repo refName expectedId newId` | Replaces the direct reference when its current ID matches the expected ID. |
| `tgit2::export_bare repo commitId directory` | Writes a standalone bare repository with a single branch named `main` and the selected commit's reachable history. Returns the tip ID. |
| `tgit2::verify repo commitId` | Checks that Git can traverse the commit history and find its referenced objects. Returns the requested commit ID on success. |

Use native filesystem paths and full hexadecimal commit IDs. The destinations for
`init`, `worktree add`, and `export_bare` must be new directories with existing
parents. A worktree name is one branch-name component. Each checkout owns a
branch under `refs/heads/tgit2-worktrees/`. Export or retain a reference to a
commit before removing its checkout. Commits use the identity
`tgit2 <tgit2@localhost>`.

## Fetch and inspect committed trees

Use a bare repository to download selected objects without creating a checkout.
A fetch returns a dictionary with the selected reference and its peeled commit
ID. It writes objects and shallow boundaries. The caller chooses when to
publish the new tip.

```tcl
package require tgit2 0.5.0
set repo [file normalize mirror.git]
tgit2::repository bare $repo
set tip [tgit2::fetch $repo https://github.com/jerily/tgit2.git HEAD 1 16777216 30]
set ref [dict get $tip ref]
set id [dict get $tip id]
tgit2::ref set $repo $ref $id
tgit2::ref head $repo $ref
set files [tgit2::read_dir $repo $id {} true 10000]
set readme [encoding convertfrom utf-8 [tgit2::read_file $repo $id README.md 1048576]]
```

| Command | Result |
| --- | --- |
| `tgit2::repository bare directory` | Exclusively create a bare repository with an unborn branch. |
| `tgit2::fetch repo url ref depth maxBytes timeoutSeconds` | Download a single branch, tag, remote HEAD or full ID supported by the server. Returns `ref` and `id`. A depth of 0 requests full history. |
| `tgit2::ref set repo refName commitId` | Create or replace a direct reference in a bare repository. Use `ref update` when you need an expected-ID check. |
| `tgit2::ref head repo branchRef` | Select an existing local branch as HEAD in a bare repository. |
| `tgit2::ref list repo` | Dictionary of direct reference names and their object IDs. |
| `tgit2::resolve repo refOrId` | Resolve HEAD, an exact reference name or a full ID to a commit, peeling tags. |
| `tgit2::read_dir repo commitId path recursive maxEntries` | Entries with relative path, type, numeric mode and object ID. An empty path selects the root. |
| `tgit2::read_file repo commitId path maxBytes` | Original bytes of a regular file. Symlinks and submodules are never followed. |
| `tgit2::diff_tree repo fromId toId files\|patch maxEntries maxPatchBytes` | File dictionaries with path and status (added, modified or deleted), or a unified patch. Renames produce a deletion and an addition. |
| `tgit2::log repo commitId limit` | Walk the available history, returning id, time in epoch seconds and up to 1024 bytes of the subject. |
| `tgit2::pack repo commitIds maxBytes` | Return a Git pack containing the union of the selected commit histories. |
| `tgit2::unpack repo bytes` | Index and import a pack into the object database. Recreate references and shallow boundaries separately. |

Pack bytes contain objects only. For shallow histories, preserve the repository's
`shallow` file and restore the applicable boundary IDs before walking or
verifying commits. Use `verify` to check the selected histories after import.

For HTTPS authentication, use `tgit2::fetch_https` with the same arguments
as `fetch` followed by the name of a local variable holding a two-element
list of username and password. Pass an empty variable name for anonymous
access. `tgit2::probe_https repo url credentialVar` reads the advertised
default branch without downloading objects. A public remote may succeed
without challenging for credentials. Keep secrets out of URLs and logs.

The fetch and probe commands use the supplied URL literally, skip URL rewrites,
disable proxies and refuse redirects. Fetch checks the byte and time
budgets during transfer and at completion. To bound socket waits and individual
objects, the application launcher can call `tgit2::limits 5000 20000 16777216`
once before starting workers. These are **process-wide** libgit2 settings for
connect milliseconds, I/O milliseconds and maximum packed object size in bytes.
Use a worker deadline for a hard limit on the complete job.

## Separate metadata directories and snapshots

To keep a portable working directory with its Git metadata under a custom name,
use a fresh metadata directory directly inside the worktree. Both paths remain
valid after moving the tree together.

```tcl
set work [file normalize workspace]
file mkdir $work
set repo [file join $work .history]
tgit2::repository init $repo $work "Example Author" author@example.invalid "Initial snapshot"
set ignores {/build/}
set id [tgit2::snapshot amend $repo $work $ignores]
```

| Command | Result |
| --- | --- |
| `tgit2::repository init gitDir workDir author email message` | Exclusively creates a new metadata directory and returns the initial commit ID. Uses libgit2's configured initial branch. |
| `tgit2::repository configure gitDir workDir` | Sets an existing repository's local `core.bare=false` and `core.worktree=..` together. |
| `tgit2::repository open gitDir workDir` | Checks that libgit2 can open the given repository with this worktree. |
| `tgit2::repository path repository` | Returns the absolute metadata directory, including the linked checkout's own metadata path when applicable. |
| `tgit2::repository ahead_behind repository localRef upstreamRef` | Returns a two-element list containing the local reference's ahead and behind commit counts. Both arguments are reference names, for example `HEAD` and `refs/remotes/origin/main`. |
| `tgit2::snapshot amend gitDir workDir ignoreRules` | Stages eligible worktree changes, including deletions, and replaces the HEAD commit's tree. Returns its full ID and preserves the commit's parents, identity, timestamps and message. |
| `tgit2::snapshot reset gitDir workDir ignoreRules` | Hard-resets tracked files and the index to HEAD. Local modifications to tracked files are discarded. |
| `tgit2::snapshot untracked gitDir workDir ignoreRules` | Lists untracked paths relative to the worktree. Untracked directories have a trailing slash. |

Repository lookup stays at the supplied directory. The snapshot operations
honor repository ignore files and the supplied Tcl list of additional Git
ignore rules for that call. The metadata directory itself is excluded. Choose a metadata directory name
without line breaks so Git can represent it as a literal ignore rule.
Use an empty list for no additional rules.

A libgit2 error from a repository or snapshot subcommand provides the Tcl
error code `{TGIT2 subcommand returnCode errorClass}`. Validation failures can
report the shorter `{TGIT2 subcommand}`.

## Build from source

Use CMake, Tcl 8.6 or 9.x development files, and libgit2 1.9.7 with HTTPS support.
Set `prefix` to the dependency installation containing the target Tcl headers,
stub library, shell and libgit2 CMake package. Build once for each Tcl major ABI.

```sh
prefix=/absolute/path/to/dependency/prefix
cmake -S . -B build -DCMAKE_PREFIX_PATH="$prefix" \
    -DTCL_INCLUDE_PATH="$prefix/include" -DTCL_LIBRARY_DIR="$prefix/lib" \
    -DCMAKE_INSTALL_PREFIX="$prefix"
cmake --build build
ctest --test-dir build --output-on-failure
# Optional HTTPS test with a temporary local certificate, Python 3 and OpenSSL.
TCLLIBPATH="$PWD/build" python3 tests/https.py tclsh9.1
cmake --install build
```

A separate libgit2 installation can be selected with `-Dlibgit2_DIR` pointing to
its directory containing `libgit2Config.cmake`. The tests also use the Git CLI to
check interoperability.
