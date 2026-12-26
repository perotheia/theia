# Vehicle application tests

End-to-end tests of vehicle apps that treat the platform as a stable
base — failures here usually mean the app, not the platform.

The in-repo **demo** app's tests do NOT live here. The demo is a seed
that CI grafts onto a fresh workspace (`ci/demo/`), and its test is:

- `ci/test/gen_chain.robot` — the .art→package gen pipeline test (runs in ci/run.sh s2 against a fresh scaffold)

This directory is for OTHER vehicle-app tests — vendor-shipped and
integrator-shipped apps that consume the platform from their own
workspaces. (The framework's own selftests are under
`testing/scenarios/_selftest/`.)
