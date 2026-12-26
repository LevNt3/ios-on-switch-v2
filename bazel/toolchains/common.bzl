"""Shared Apple-clang CcToolchain features for the user-space and kernel toolchains."""

load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load(
    "@rules_cc//cc:cc_toolchain_config_lib.bzl",
    "env_entry",
    "env_set",
    "feature",
    "flag_group",
    "flag_set",
    "variable_with_value",
)
load("@xcode//:defs.bzl", "DEVELOPER_DIR")

def apple_env_set(actions):
    return env_set(
        actions = actions,
        env_entries = [
            env_entry("PATH", "/usr/bin:/bin:/usr/sbin:/sbin"),
            env_entry("DEVELOPER_DIR", DEVELOPER_DIR),
            env_entry("LC_ALL", "C"),
            env_entry("LANG", "C"),
            env_entry("TZ", "UTC"),
            env_entry("ZERO_AR_DATE", "1"),
        ],
    )

def user_compile_flags_feature(actions):
    return feature(
        name = "user_compile_flags",
        enabled = True,
        flag_sets = [flag_set(actions = actions, flag_groups = [flag_group(
            flags = ["%{user_compile_flags}"],
            iterate_over = "user_compile_flags",
            expand_if_available = "user_compile_flags",
        )])],
    )

def compile_io_and_archiver_features(compile_actions):
    return [
        feature(
            name = "dependency_file",
            enabled = True,
            flag_sets = [flag_set(actions = compile_actions, flag_groups = [flag_group(
                flags = ["-MD", "-MF", "%{dependency_file}"],
                expand_if_available = "dependency_file",
            )])],
        ),
        feature(
            name = "compiler_output_flags",
            enabled = True,
            flag_sets = [flag_set(actions = compile_actions, flag_groups = [flag_group(
                flags = ["-o", "%{output_file}"],
                expand_if_available = "output_file",
            )])],
        ),
        feature(
            name = "compiler_input_flags",
            enabled = True,
            flag_sets = [flag_set(actions = compile_actions, flag_groups = [flag_group(
                flags = ["-c", "%{source_file}"],
                expand_if_available = "source_file",
            )])],
        ),
        feature(
            name = "archiver_flags",
            enabled = True,
            flag_sets = [flag_set(actions = [ACTION_NAMES.cpp_link_static_library], flag_groups = [
                flag_group(flags = ["rcs", "%{output_execpath}"], expand_if_available = "output_execpath"),
                flag_group(
                    iterate_over = "libraries_to_link",
                    expand_if_available = "libraries_to_link",
                    flag_groups = [
                        flag_group(
                            flags = ["%{libraries_to_link.name}"],
                            expand_if_equal = variable_with_value(name = "libraries_to_link.type", value = "object_file"),
                        ),
                        flag_group(
                            flags = ["%{libraries_to_link.object_files}"],
                            iterate_over = "libraries_to_link.object_files",
                            expand_if_equal = variable_with_value(name = "libraries_to_link.type", value = "object_file_group"),
                        ),
                    ],
                ),
            ])],
        ),
    ]
