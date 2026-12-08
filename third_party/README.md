# third_party

Submodules and copied libraries live here. Nothing is added until the port
needs it; the list below is the expected set with the reason for each.

| Library | Needed for | Notes |
| --- | --- | --- |
| SPIRV-Cross | GCN shader → SPIR-V output and disassembly | used by shadPS4's shader backend |
| Vulkan-Headers | always | already a system dependency for `gpu/` |
| SPIRV-Headers | shader backend | if not taken transitively |
| libatrac9 | `libSceAjm` (ATRAC9 audio) | only if Peggle 2 actually decodes ATRAC9 — check with a call trace before adding |
| imgui | debug overlay (frame stats, pipeline view) | keep behind a build option |
| SDL3 | window, input, gamepad | the honest choice for Linux+Windows; the launcher and `libScePad` both need it |

Policy:

- Prefer submodules over copied files so the upstream commit is visible.
- Never vendor a library whose licence is incompatible with the GPL-2.0 position
  in [../docs/LEGAL.md](../docs/LEGAL.md). NVIDIA's DLSS SDK, for example, would
  have to stay optional and out of the source tree.
- Record any local patch as a `.patch` file next to the submodule and mention it
  in [../docs/REFERENCES.md](../docs/REFERENCES.md).
