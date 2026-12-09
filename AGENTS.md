# Repository instructions

- libforward is a standalone public repository.
- Do not create worktrees under `~/projects`. Use `~/work-trees` or `/tmp` and remove them when finished.
- Never leave your work uncommitted. Preserve work made by other sessions.
- Read `docs/ENGINEERING_HANDOFF.md` before changing the architecture.
- Keep builds, public documentation and bundled tests independent of private application checkouts. Keep changes scoped to this repository.
- A stock engine, trimmed engine or LibGodot build is a reference or intermediate step, not completion of standalone extraction.
- Keep Godot application startup, editor, scripting, UI and SceneTree outside the target library. Retain and document the rendering scene/culling machinery needed by Forward+.
- Preserve upstream and third-party license notices. Do not import GPL/AGPL code into the MIT project without explicit user direction and a license review.
- This repository is public. Use redistributable synthetic test scenes; keep private character models, project files and training assets outside Git.
- Validate native precision, normals, materials and incremental texture updates. Distinguish real GPU timings from headless/dummy structural tests.
- Document actual progress and unresolved dependencies. Do not describe a dependency as removed merely because its API is no longer called.
