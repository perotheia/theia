"""The pinned iceoryx (2.95.4), for RDS: a module extension, not a bazel_dep.

Why an extension: a bazel_dep puts iceoryx's own module graph into every build of
Theia. That graph carries buildifier_prebuilt, which registers toolchains for the
whole build, so a target that never uses RDS (an AGL car's build, offline) still
has to fetch it. An extension's repositories are fetched only when a target asks
for one of them: @iceoryx is fetched by RDS's transport and by iox-roudi, and by
nothing else.

The source and patches are those of the BCR's iceoryx 2.95.4 (source.json):
  2433.diff, 2436.diff  the BCR's fixes to iceoryx's BUILD files.
  (2371+2437+2439.diff touches only MODULE.bazel, which an extension repository
  ignores, so it is left out.)
  theia-no-buildifier.diff  ours: the root package's buildifier targets go, so
  that loading it (//:VERSION, //:feature_acl) needs no buildifier_prebuilt.
cpptoml 0.1.1 is the BCR's too, with its BUILD file (cpptoml.BUILD.bazel).
The other names iceoryx's BUILD files use (rules_cc, platforms, bazel_skylib)
resolve to Theia's own bazel_deps. googletest (its tests) and ncurses (its
introspection tool) are not provided: those packages are never built here.

To raise the version: take url, integrity, strip_prefix and patches from the
BCR's modules/iceoryx/<version>/source.json and check theia-no-buildifier.diff
still applies.
"""

load("@bazel_tools//tools/build_defs/repo:http.bzl", "http_archive")

def _iceoryx_impl(mctx):
    http_archive(
        name = "iceoryx",
        url = "https://github.com/eclipse-iceoryx/iceoryx/archive/refs/tags/v2.95.4.tar.gz",
        integrity = "sha256-gsT+dQfRYJ4SdaBKP+gniuIGIKow4e7eY/lqnCMwirY=",
        strip_prefix = "iceoryx-2.95.4",
        patch_args = ["-p1"],
        patches = [
            Label("//third_party/iceoryx:patches/2433.diff"),
            Label("//third_party/iceoryx:patches/2436.diff"),
            Label("//third_party/iceoryx:patches/theia-no-buildifier.diff"),
        ],
    )
    http_archive(
        name = "cpptoml",
        url = "https://github.com/skystrife/cpptoml/archive/refs/tags/v0.1.1.tar.gz",
        integrity = "sha256-I69yRoz9QECYTUag3SpglThXnHjdxCnWuP16EKbiRAM=",
        strip_prefix = "cpptoml-0.1.1",
        build_file = Label("//third_party/iceoryx:cpptoml.BUILD.bazel"),
    )
    return mctx.extension_metadata(reproducible = True)

iceoryx = module_extension(implementation = _iceoryx_impl)
