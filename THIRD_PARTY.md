# Third-party notices

Godot Engine is MIT licensed. The pinned upstream root license is preserved at
`third_party/godot.LICENSE.txt`; `upstream.json` records the source revision.

The build probes compile selected sources from the pinned Godot checkout.
The extraction patches modify files in that checkout, preserving their original
notices. Godot's third-party components have additional notices in its
`COPYRIGHT.txt` and component directories. Preserve the applicable notices as
the dependency closure is selected.

The MIT license for this repository covers new project material; it does not
relicense upstream components, third-party application code, character models or external assets.
