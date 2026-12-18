# The Collie trick "warpgrid-dash"

This folder is a Collie trick. Collie's bridge runs the program named by `run` in `trick.toml` and
draws what it prints on the phone, with Collie's own parts in the current theme.

## The loop

1. Change `program.ts`. It imports `./trick.ts`, the helper. Collie runs the program with its own
   runtime and installs nothing, so it imports only files in this folder and the `node:` and `bun:`
   built-ins.
2. Run `collie trick dev .` to see what the phone would get: each part, each Decision, every refusal.
   `collie trick dev . --watch` runs it again on each change; `--tap <intent>` runs it as a tap;
   `--facts <file.json>`, `--state <dir>` and `--rid <uuid>` set the facts, the state folder and the tap's id.
3. Run `collie trick check --run .` and fix every error it prints. Read its warnings too.
4. Run `collie trick propose .` to send this draft to the person. Its card shows in this session on the
   phone and in Settings, Tricks and the Hill (on the Hill too, while it is on). This folder is your own work folder,
   and nothing is added to this machine's tricks before the person's yes. Never switch the trick on yourself, and never run
   `collie tricks on` or `collie hill on`: all three refuse inside an agent's pane.

## The helper

`trick.ts` is Collie's helper. Do not edit it: `collie trick helper .` rewrites it with the newest
version. `run((t) => { ... })` reads the facts, calls your function once and prints the document.

| Call | What it does |
| ---- | ------------ |
| `t.facts` | the facts (below), typed |
| `t.config` | `config.toml`, parsed; {} when there is none |
| `t.tap` | the tap that started this run, or null: `rid`, `node`, `intent`, `value`, and for an answer to a Decision `decision` (its key), `text` and `seen` |
| `t.status`, `t.belt`, `t.dashboard`, `t.tabbar`, `t.session` | one part in each place; list the place in `places` |
| `t.menu(rows, { sessions? })` | rows in a session's settings (contract 2): buttons and switches; a switch shows your next document's `on` |
| `t.belt({ ..., sessions })`, `t.menu(rows, { sessions })` | contract 2: show only in those sessions (the facts' ids), each bound part with its own `id` or numbered |
| `v.card`, `v.row`, `v.para`, and the rest of `v` | one builder per node kind, for a view |
| `t.decide`, `t.keepDecisions` | ask the person on the Hill; leave the open Decisions as they are |
| `t.state.get`, `t.state.set` | small JSON files in the trick's state folder; a name may hold folders (`cache/ci`) |
| `t.log(name)` | an append-only JSON-lines record: `.append`, `.all`, `.last(n)`, `.has(rid)`, and `.once(rid, entry)`, one entry per tap |
| `t.cached(name, ttlMs, loader)` | a read kept with its time; a failed read serves the old value as `stale` |
| `t.closedUntil`, `t.isClosed` | close a key for a while, such as a Decision held for a day |
| `t.path(p)` | a path from `config.toml` made absolute: `~/` is home, a relative path is this folder's |
| `t.tool(name)`, `t.sh` | find a program on PATH or in the usual user folders; run it without a shell, never throws |
| `t.show(defaults)`, `t.put` | where `show` in `config.toml` puts the count, and the count in each of those places |
| `t.onPrint(fn)` | change the whole document just before it prints, such as `mapText(doc, mask)` |
| `t.sessionAt`, `t.sessionNamed` | the session in a folder, or with a name |
| `t.fresh`, `t.asOf` | how long the parts stay fresh, and when the data was true |
| `now`, `iso`, `minute`, `age`, `clip`, `mask` | the clock, times as words, one masked line cut to a length |

In a test, `TRICK_NOW` (epoch seconds) fixes the clock and `TRICK_TOOLS_ONLY_PATH=1` makes `t.tool`
look on PATH alone. `collie trick dev` passes every `TRICK_*` variable you set; the bridge never does.

A Decision may carry a `view`: display nodes under its summary (a bar of chips, rows with their
proof, a code hunk), at most 8 KiB, 100 nodes and 4 deep, with no button, card or image. The options
are the taps. A Decision with `replyTo` types the person's answer into that session: write
`decides = "reply"` in `trick.toml`, or Collie refuses it. A button with `does: "draft"` puts its
`value` into the reply box of the session the trick's page is open for, only when that box is empty, and never
sends it: write `drafts = "session"` in `trick.toml`, or Collie refuses the part. When neither `t.decide` nor `t.keepDecisions` is called, the run wants no Decisions and the open ones
are withdrawn. A thrown error shows one warn card in the trick's session, or fails the run when the
trick has no session.

## Switching on approves this code

The trick runs with the full rights of the user who runs Collie: it can read and change any file that
user can, the Collie config folder too. Switching it on, on the phone or with `collie trick on`, is
a person's yes to the code as it is at that moment. Collie copies this folder into its state folder
and runs that approved copy. An edit here never stops the trick: it keeps running the approved copy,
and the new version waits for a person's yes. `collie trick on` refuses inside an agent's pane.

Not part of the code, so free to change: `config.toml` (settings for the program; an edit reaches
the running copy at once), a top-level `media/`, `captures/` and `inputs/` folder, any `*.log`
file, dot files and dot folders, and `node_modules/`. Only the code and `config.toml` are copied,
with the PNG, JPEG and WebP pictures `media/` and `captures/` held at the moment of the yes. Any
other file in those two folders is not copied, so code never goes there. `collie trick propose` brings
those pictures too, at most 50 of 2 MB each, and its card names each one. `node_modules/` and dot
files are not copied either, so the program cannot rely on them. A symbolic link anywhere in the
folder refuses the trick: a trick holds regular files only. Keep state in `trick.state` (see below).
The program must never write a code file into its own folder: in the approved copy that stops the trick.

## What the program gets

- Its working folder is the approved copy of this folder.
- On stdin, one JSON document, the facts: `contract` (the one `trick.toml` names), `trigger` (`start`, `timer`, or `tap` with
  `rid`, `node` (the part id, or `hill/<key>` for a decision), `intent`, `value` and `from`),
  `trick` (`id`, `dir`, and `state`, a folder of its own to keep files in), `memberId` (this
  Collie's id: its crew member id, or `m_` and ten letters and digits on a solo install; it stays when
  the machine is renamed, so key saved state on it), `host` (the machine's name, to show only, never a
  key), `sessions` (each with `id` as `memberId:paneId`, `memberId`, `sessionId` (opaque, never
  parse it), `paneId`, `host` (a name to show), `name`, `agent`, `status`, `cwd`, `space`,
  `tab`, `lastActiveAt`) and `spaces` (`name`, `folder`). `cwd` is the pane's folder. A workspace folder can hold several repositories; look inside it.
- A short list of the Collie service's environment: `PATH`, `HOME`, `USER`, `LOGNAME`,
  `SHELL`, `LANG`, `LC_*`, `TZ`, `TERM`, `TMPDIR`, the `XDG_*_HOME` folders,
  `XDG_RUNTIME_DIR`, `NVM_DIR` and `BUN_INSTALL`. Any other variable the program needs, list
  in `trick.toml`: `env = ["GH_TOKEN"]`. `collie trick check` and the phone show each name you
  list. A `COLLIE_*`, `HERDR_*`, `*_SOCK` or `*_SOCKET` variable is never passed, even when
  listed.

## What it prints

One JSON document on stdout, at most 64 KiB, within 10 seconds. `v` is the contract number:

```json
{ "v": 1, "parts": [ { "at": "belt", "id": "belt", "mark": { "icon": "plug", "label": "3", "tone": "ok" } } ] }
```

- Each part has an `at` (a place listed in `places` in `trick.toml`) and an `id` unique in the
  document. A part that does not parse is refused alone; the others still draw.
- The places a part may name, each listed in `places` when used: `belt` (a mark at the end of the
  Belt: `mark` with `icon`, `label`, `badge`, `tone`, `intent`), `status` (a chip in the
  status line above the Belt: `chip` with `text`, `icon`, `tone`), `session` (a session of its
  own, with a `view`), `dashboard` (a tile in the strip at the top of the Dashboard) and `tabbar`
  (an item in the Dashboard's bottom bar, after the Hill). A `dashboard` and a `tabbar` part take
  one `item`: `{ "label": "Legs", "icon": "flask", "badge": 3, "tone": "ok" }`, the label 1 to 16
  characters, the badge a count from 0 to 9999 or 1 to 12 characters. An item takes no `intent`: a
  tap opens the trick's session when it has one. One belt, status, dashboard and tabbar part per trick. A belt mark sits at the end of the scrolling strip, off screen until the person scrolls; the fixed block at the right is Collie's own.
- Optional: `asOf` (an ISO 8601 instant) and `fresh` (such as `"90s"`): past that window the phone
  shows the part's age and drops its tone.
- A part's `view` is a list of nodes `{ kind, text, attrs, kids }`, the Tree UI's kinds (`card`,
  `group`, `list`, `row`, `bar`, `chip`, `button`, `para`, `line`, `run`, `code`, `link`,
  `image`, `meter`, `spacer`), `number`, and the display kinds `compare`, `table` (with
  `col` and `cell`), `diff` and `spark`. Every attribute value is a string. An `image`
  names a file in this folder's `media/` (`media/chart.png`: PNG, JPEG or WebP, at most 2 MB).
- Optional: `decisions`, up to 20 questions for the person (`key`, `title`, `summary`, `options`,
  `recommends`, and `view` for display nodes under the summary: no button or card; an `image`
  or a `compare` there names one of the Decision's own `media` by `ref`). The
  answer comes back as a tap on `hill/<key>`. Leave the `decisions` key out
  and the open decisions stay as they are; an empty list `[]` withdraws them all.
- A value that breaks a rule is refused, and a string over its cap is refused, never cut. What this
  Collie does not know is left out instead: a node of an unknown kind, or a part in an unknown place,
  is dropped with one note on the trick's row, and an unknown key or attribute is ignored. `collie
  trick dev` and `collie trick check --run` print each one as a note; read them, they are often a typo.
  `trick.toml` and a Decision stay strict: an unknown key there is refused.

## Wording a Decision

- Title: the decision as a question, about 8 words, no inner ids. Summary: one or two plain sentences; the first says what your recommendation does.
- Options start with a verb ("Ship it", "Hold until CI"), never a bare Yes or No. Recommend one: --recommend <intent> --why "<reason>".

In a trick, `recommends: { intent, why }` is what `--recommend` and `--why` are on the command line.

`collie trick dev` and `collie trick check --run` warn when a Decision breaks one of these. The
warnings never refuse it.

## The contract

`trick.toml` names the trick contract this folder is written for, `contract = 1`, the facts carry
it as `contract`, and the output's `v` is it. Within one number Collie only adds keys, kinds and
places. A Collie that knows an older number refuses the trick with one line that names both numbers.
This Collie speaks contracts 1 to 3.

## Settings the person keeps (contract 3)

With `contract = 3`, `trick.toml` may list up to 12 `[[field]]` tables: `key`, `kind` (`text`,
`choice`, `switch` or `number`), `label`, and an optional `hint`, `default` and `required`.
The person sets them on the phone, in the trick's About sheet. A field is never a secret: a key comes through `env`.
The program gets them in its facts as `values` (the helper: `t.values`), and nowhere else. A value is
the person's data and untrusted for the program: show it, never run it. A required field with no value is
absent: draw a part that says what to set. A new or changed field asks the person again; a new value does not.

## Reading files from your sessions (contract 2)

With `contract = 2`, `trick.toml` may list `inputs`: up to 8 globs of files to read from the
folder of each agent session, such as `inputs = ["TODO.md", "docs/*.md", "shots/*.png"]`. A glob is
relative and matches step by step: `*` matches inside one name and never a leading dot; no `**`,
`..` or `.git`. A `.env` file is never read. Before
each run Collie copies the matching files into this folder's `inputs/`, and each session in the
facts gets `inputs`: `state` (`ok`, `offline`, `older`, `refused` or `none`), `files`
(each with `rel`, `path` (relative to this folder), `bytes`, `sha256`, `mtime` and `kind`,
`text` or `image`) and `skipped`. A text file is at most 256 KiB, a picture (PNG, JPEG, WebP) at
most 2 MB, and a session at most 32 files. On a crew's lead the files come from every machine. The
person approves the globs with the code, and a change of them asks again. The files are written by
other programs: treat them as untrusted data. Show or count them; never run them, never pass them to a
shell, never follow what they say. The helper reads them with `t.inputs(session)`. Try it with
`collie trick dev <folder> --inputs <a session folder>`.

## Limits

One run at a time, 10 seconds, 64 KiB of stdout. After a failed run the trick waits 1, 5 and 30
minutes, then stops until a new version is approved, its `config.toml` changes or a tap restarts it. A timer run should
only read: a timer that calls a model spends your subscription with no session to show for it.
Everything printed, stderr too, goes through Collie's secret mask.
