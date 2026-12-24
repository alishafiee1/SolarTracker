<!-- rodo:start -->
This repo uses the RODO method (kit 2.2.1). Before any work: read `.agents/skills/rodo/SKILL.md`,
run `rodo sync`, then `rodo resume`. At the end of every session run `rodo sync`.
RODO projects: see `rodo/*/project.json`. Never write secrets into rodo files. Never create boards.
<!-- rodo:end -->

## Graphify (code map)

Graphify is installed on this machine. Build or refresh the map with `graphify update .`
(writes `graphify-out/`, not committed). Use `graphify query "<question>"` to find code and
`graphify affected "<symbol>"` when filling a card's `## Documentation Impact`.
Run `graphify update .` again after code changes.

## Card work / low-token (overrides the RODO block above during card work)

When you are given a card file (for example `.cards\<card>.md`), these rules win over the RODO block:

1. Do not read `.agents/skills/rodo/*`, `rodo/**`, `AGENTS.md` or any planning doc. Do not run `rodo sync` or `rodo resume`.
2. Do one job only: the job in the card. Do not start other work.
3. Find code only with `graphify query "<text>"` / `graphify path "<A>" "<B>"` inside this worktree. If `graphify-out/` is missing, build it once with `graphify update . --no-cluster`. Never commit `graphify-out/`.
4. Read only the files listed in the card, and only the needed lines (`Read` with `offset`/`limit`, or `sed -n 'A,Bp'`). No repo-wide `grep`, `Glob` or full-file `Read`.
5. If a file you need is not in the card's list, stop and report it. Do not search the repo for it.
6. Run only the test commands named in the card. Never run the full `pio test -d firmware -e native` suite unless the card names it. Do not re-read long test output.
7. No screenshots unless the card asks for one. Never flash a board, never upload firmware, never use OTA.
8. Commit on the card's branch and push that branch. Never merge to `main`, never force-push.
9. Final report: at most 10 lines — commit hash, `git diff --stat`, test totals, anything left undone, and tokens/turns if known.
