"""Thin version-pinned wrappers over //kernel/rules:xnu_objects.bzl for XNU 12377.121.6."""

load("//kernel/rules:xnu_objects.bzl", _XNU_COMPONENTS = "XNU_COMPONENTS", _XnuObjectsInfo = "XnuObjectsInfo", _by_profile = "by_profile", _xnu_objects_for = "xnu_objects_for")
load(":switch_objects.bzl", "SWITCH_COPTS")

XNU_COMPONENTS = _XNU_COMPONENTS
XnuObjectsInfo = _XnuObjectsInfo
by_profile = _by_profile

def xnu_objects(name, component, table, release, srcs = None, **kwargs):
    _xnu_objects_for("12377.121.6", name, component, table, release, extra_copts = SWITCH_COPTS, srcs = srcs, **kwargs)
