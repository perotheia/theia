"""seed.py: a store that does not answer is not a seeded store.

per answers GetConfig / PutConfig also when etcd is away: status 4 (PerClient_handlers.cc kUnavailable), mod_rev 0.
seed.py looked at neither, returned 0, and `theia start` printed "config
defaults seeded" (and stopped its retries) with nothing stored.
"""
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent / "tdb"))
sys.path.insert(0, str(Path(__file__).resolve().parent / "migrate"))
pytest.importorskip("artheia")
import seed  # noqa: E402

CFG = {"configs": {"a": {"art_package": "p", "proto_type": "A", "digest": "d", "values": {}},
                   "b": {"art_package": "p", "proto_type": "B", "digest": "d", "values": {}}}}


class _Per:
    def __init__(self, get, put):
        self.puts = []
        outer = self

        class _Codec:
            def encode(self, *_a, **_k):
                return b""

        class _Ctx:
            codec = _Codec()

        class _Probe:
            def call(self, _t, op, **kw):
                if op == "GetConfig":
                    return dict(get)
                outer.puts.append(kw["target_node"])
                return dict(put)

        self.ctx, self.probe = _Ctx(), _Probe()

    def target(self, n):
        return n


def test_all_stored():
    per = _Per({"status": 0, "mod_rev": 0}, {"status": 0})
    assert seed.seed_defaults(per, CFG) == (2, 0)


def test_store_away_on_get_writes_nothing_and_counts():
    per = _Per({"status": 4, "mod_rev": 0}, {"status": 0})
    assert seed.seed_defaults(per, CFG) == (0, 2)
    assert per.puts == []


def test_store_away_on_put_is_not_seeded():
    per = _Per({"status": 0, "mod_rev": 0}, {"status": 4})
    assert seed.seed_defaults(per, CFG) == (0, 2)


def test_somebody_else_stored_it_first():
    per = _Per({"status": 0, "mod_rev": 0}, {"status": 1})
    assert seed.seed_defaults(per, CFG) == (0, 0)
