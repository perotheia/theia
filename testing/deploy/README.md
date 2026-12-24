# Deploy / OTA test suite

Automated coverage for the Puppet→Ansible + Mender OTA features (the deploy stack
migration). Hermetic — **no live rig required** (the end-to-end was hand-verified on
rig1-central; these guard the artifacts from drift and run in CI).

Run:
```sh
python -m pytest testing/deploy/ -q
```

| file | covers |
|---|---|
| `test_ansible.py` | provision/orchestrate `--syntax-check`, `ansible-lint --profile production`, task-include completeness, inventory. Needs `ansible-core` + `ansible-lint` (auto-skips if absent). |
| `test_fleet.py` | `fleet.py` Mender Management-API client — oss(v4)/hosted(v2) path layout, bearer auth, multipart upload framing, deployment creation, CLI. urllib mocked. |

Deps beyond the base venv: `ansible-core`, `ansible-lint` (for `test_ansible.py`).
The fleet tests use only the stdlib.
