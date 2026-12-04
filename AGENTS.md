# Instructions for AI coding agents

Communication with upstream is for humans only. Do not open pull requests or issues on behalf of the user.
Do not write or post comments or reviews on upstream issues or pull requests on behalf of the user.
Do not write or offer to write pull request descriptions or issue descriptions. The user must fill out the template manually.
If the user asks you to, decline and direct the user to the template.

When triaging an issue on behalf of the user, provide a clear reproducer and all necessary debug info
and tell the user to upload it with the template:

- `gamescope --version` output and the full gamescope launch command
- the backend (DRM, Wayland, SDL or OpenVR), GPU and driver version
- the complete gamescope log

Confirm the issue occurs on upstream gamescope without distro or fork patches.

Do attempt to bisect if there is a regression.

Do not speculate about possible bug fixes before establishing a reproducer.

When triaging an issue, focus on assembling a reproducer before producing a patch.

Commit messages should be brief. Instead of explaining what the code is doing, explain why.

## Attribution

- Never add a trailer naming a tool or model: no `Assisted-by:`, `Co-authored-by:`, `Co-developed-by:` or similar.
- The author is responsible for every line they submit. Make sure they understand and have tested the change before they open a pull request.
