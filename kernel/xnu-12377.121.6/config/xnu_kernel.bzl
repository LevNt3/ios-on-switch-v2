"""Thin version-pinned wrappers over //kernel/rules:xnu_kernel.bzl for XNU 12377.121.6."""

load(
    "//kernel/rules:xnu_kernel.bzl",
    "xnu_exports_for",
    "xnu_kernel_for",
    "xnu_link_objects_for",
    "xnu_object_names_for",
    "xnu_version_c_for",
)

_VERSION = "12377.121.6"
_DARWIN = "25.5.0"

def xnu_version_c(name, **kwargs):
    xnu_version_c_for(_VERSION, _DARWIN, name, **kwargs)

def xnu_exports(name, **kwargs):
    xnu_exports_for(_DARWIN, name, **kwargs)

def xnu_object_names(name, **kwargs):
    xnu_object_names_for(_VERSION, name, **kwargs)

def xnu_link_objects(name, **kwargs):
    xnu_link_objects_for(_VERSION, name, **kwargs)

def xnu_kernel(name, **kwargs):
    xnu_kernel_for(_VERSION, name, **kwargs)
