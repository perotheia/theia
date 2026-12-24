# Skills

Project skills for Claude Code, tracked here in `contrib/skills/` so they're
versioned with the repo and shared across the team. A subdirectory with a
`SKILL.md` (plus optional `references/`) is one skill; `work-with-me/` has
none and is an MCP plugin.

| Skill | What it's for |
| --- | --- |
| [`theia/`](theia/SKILL.md) | Orientation refresher for the whole project — the `.art` DSL, FCs, the Theia runtime, the supervisor, and the .art→manifest→build→deploy pipeline. Start here. |
| [`tasks/`](tasks/) | A task-note kanban workflow (BACKLOG, TODO, PROGRESS, DONE). The board it works on is not part of this repository. |
| [`work-with-me/`](work-with-me/README.md) | Not a skill: an MCP plugin that watches the human's edits so the agent can review them. `.mcp.json` wires it; it needs no link under `.claude/skills/`. |

## First-time setup: link them into `.claude/skills/`

Claude Code discovers project skills under `.claude/skills/`. That directory
is **local agent state** (gitignored), so a fresh checkout has to relink the
tracked skills into it once. From the repo root:

```sh
mkdir -p .claude/skills
# Prune any dangling links (e.g. a skill that was renamed or removed).
for l in .claude/skills/*; do [ -e "$l" ] || rm -f "$l"; done
# (Re)link every tracked skill (a directory that has a SKILL.md).
for d in contrib/skills/*/; do
    [ -f "${d}SKILL.md" ] || continue
    name=$(basename "$d")
    ln -sfn "../../contrib/skills/$name" ".claude/skills/$name"
done
```

This is fully idempotent and self-healing: the first loop drops links whose
target is gone, the second adds/repoints one per tracked skill. `ln -sfn`
(`-f` replace, `-n` don't descend into a present target dir). The relative
target `../../contrib/skills/<name>` resolves from `.claude/skills/` back to the
repo root — keep that depth if you add links by hand.

Verify nothing dangles:

```sh
for l in .claude/skills/*; do [ -e "$l" ] || echo "DANGLING: $l -> $(readlink "$l")"; done
```

Then reload skills in your session (`/skills`, or restart Claude Code) so the
new set is picked up.

## When the skill set changes

After you add, remove, or rename a skill under `contrib/skills/`, re-run the
two-loop snippet above — it resyncs `.claude/skills/` in both directions
(prunes danglers, links new names).
