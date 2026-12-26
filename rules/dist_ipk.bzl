"""dist_ipk.bzl — kept only so BUILD glue that `theia manifest` wrote before the
rename still loads: it re-exports dist_pkg from rules/dist_pkg.bzl. Theia no
longer makes .ipk packages (RPM replaced opkg). Regenerate the glue with
`theia manifest` and this file can go.
"""

load(":dist_pkg.bzl", _dist_pkg = "dist_pkg")

dist_pkg = _dist_pkg
