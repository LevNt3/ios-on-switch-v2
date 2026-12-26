"""Thin version-pinned wrappers over //kernel/rules:xnu_objects.bzl for XNU 10063.141.1."""

load("//kernel/rules:xnu_objects.bzl", _XNU_COMPONENTS = "XNU_COMPONENTS", _XnuObjectsInfo = "XnuObjectsInfo", _by_profile = "by_profile", _xnu_objects_for = "xnu_objects_for")

XNU_COMPONENTS = _XNU_COMPONENTS
XnuObjectsInfo = _XnuObjectsInfo
by_profile = _by_profile

def xnu_objects(name, component, table, release, srcs = None, **kwargs):
    _xnu_objects_for("10063.141.1", name, component, table, release, srcs = srcs, **kwargs)
