"""Analysis tests guarding cross-config and cross-worktree cache isolation for IPSW decrypt and pretranslate rules."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@bazel_skylib//rules:write_file.bzl", "write_file")
load("//ipsw:ipsw.bzl", "ipsw_aea_decrypt")
load("//translate/arm64e/pretranslate:defs.bzl", "pretranslate_role")
load(":translated.bzl", "pretranslated_delta", "pretranslated_updates", "translated_cryptex", "translated_exec_proxy")

def _actions(env, mnemonic):
    return [a for a in analysistest.target_actions(env) if a.mnemonic == mnemonic]

def _input_paths(action):
    return [f.short_path for f in action.inputs.to_list()]

def _aea_decrypt_impl(ctx):
    env = analysistest.begin(ctx)
    (action,) = _actions(env, "IpswAeaDecrypt")
    paths = _input_paths(action)
    asserts.equals(env, [], [p for p in paths if p.endswith(".py") or "python" in p], "IpswAeaDecrypt has no Python deps")
    asserts.equals(env, 1, len(paths), "IpswAeaDecrypt takes only the AEA archive input")
    return analysistest.end(env)

_aea_decrypt_test = analysistest.make(_aea_decrypt_impl)

def _exec_proxy_impl(ctx):
    env = analysistest.begin(ctx)
    files = analysistest.target_under_test(env)[DefaultInfo].files.to_list()
    asserts.true(env, len(files) > 0, "exec proxy forwards outputs")
    for f in files:
        asserts.true(env, "-exec/" in f.path, "output {} lives in canonical exec config".format(f.path))
    return analysistest.end(env)

_exec_proxy_debug_test = analysistest.make(_exec_proxy_impl, config_settings = {
    "//command_line_option:compilation_mode": "fastbuild",
    str(Label("//bazel:profile")): "debug",
})

_exec_proxy_release_test = analysistest.make(_exec_proxy_impl, config_settings = {
    "//command_line_option:compilation_mode": "opt",
    str(Label("//bazel:profile")): "release",
})

def _delta_impl(ctx):
    env = analysistest.begin(ctx)
    (extract,) = _actions(env, "Pretranslate")
    extract_paths = _input_paths(extract)
    asserts.true(env, any([p.endswith("/translate_extract") for p in extract_paths]), "Pretranslate uses translate_extract")
    for forbidden in ("ipsw.json", "translate_tree", "stages.py", "apfs.py", "cryptex.py", "owners.py", "trustcache"):
        asserts.equals(
            env,
            [],
            [p for p in extract_paths if forbidden in p],
            "Pretranslate does not depend on " + forbidden,
        )
    dsc_plans = _actions(env, "PretranslateDscPlan")
    asserts.true(env, len(dsc_plans) > 0, "system_cryptex registers PretranslateDscPlan")
    for plan in dsc_plans:
        plan_paths = _input_paths(plan)
        asserts.true(env, any([p.endswith("/arm64e_dsc") for p in plan_paths]), "PretranslateDscPlan uses arm64e_dsc")
        asserts.equals(env, [], [p for p in plan_paths if p.endswith("/arm64e")], "PretranslateDscPlan avoids full arm64e CLI")
    return analysistest.end(env)

_delta_test = analysistest.make(_delta_impl)

def _cryptex_impl(ctx):
    env = analysistest.begin(ctx)
    (action,) = _actions(env, "TranslatedCryptex")
    paths = _input_paths(action)
    asserts.true(env, any([p.endswith("/translate_cryptex") for p in paths]), "TranslatedCryptex uses translate_cryptex")
    asserts.equals(env, [], [p for p in paths if p.endswith("ipsw.json")], "TranslatedCryptex does not depend on ipsw.json")
    return analysistest.end(env)

_cryptex_test = analysistest.make(_cryptex_impl)

def _extract_runfiles_impl(ctx):
    env = analysistest.begin(ctx)
    files = [f.short_path for f in analysistest.target_under_test(env)[DefaultInfo].default_runfiles.files.to_list()]
    for forbidden in (
        "tools/install/apfs.py",
        "tools/install/apfs_tree.py",
        "tools/install/owners.py",
        "tools/install/cryptex.py",
        "tools/install/bootstrap.py",
        "tools/install/pretranslate.py",
        "tools/install/delta.py",
        "translate/arm64e/pretranslate/stages.py",
        "translate/arm64e/pretranslate/translate_tree.py",
        "tools/trustcache/trustcache.py",
    ):
        asserts.false(env, forbidden in files, "translate_extract runfiles exclude " + forbidden)
    return analysistest.end(env)

_extract_runfiles_test = analysistest.make(_extract_runfiles_impl)

def translated_cache_tests(name):
    """Register stand-in analysis tests for IPSW AEA decrypt and pretranslate cache isolation."""
    write_file(
        name = name + "_fake_aea",
        out = name + "_fake.dmg.aea",
        content = ["stub"],
        tags = ["manual"],
    )
    write_file(
        name = name + "_fake_updates",
        out = name + "_fake.updates.json",
        content = ["{}"],
        tags = ["manual"],
    )
    ipsw_aea_decrypt(
        name = name + "_aea_fixture",
        src = ":" + name + "_fake_aea",
        filename = "fake.dmg",
        key = "base64:AAAA",
        content_sha256 = "0" * 64,
        tags = ["manual"],
    )
    pretranslate_role(
        name = name + "_role_os",
        driver = "//translate/arm64e/pretranslate:translate_tree",
        macho_tool = "//translate/arm64e:arm64e_macho",
        role = "os",
        tags = ["manual"],
    )
    pretranslate_role(
        name = name + "_role_sys",
        driver = "//translate/arm64e/pretranslate:translate_tree",
        macho_tool = "//translate/arm64e:arm64e_macho",
        role = "system_cryptex",
        tags = ["manual"],
        tool = "//translate/arm64e:arm64e_dsc",
    )
    pretranslated_delta(
        name = name + "_delta_os_exec",
        image = ":" + name + "_aea_fixture",
        out_name = name + "/delta_os",
        tags = ["manual"],
        translator = ":" + name + "_role_os",
        volume_uuid = "11111111-1111-1111-1111-111111111111",
    )
    pretranslated_delta(
        name = name + "_delta_sys_exec",
        image = ":" + name + "_aea_fixture",
        out_name = name + "/delta_sys",
        pairs = [":" + name + "_delta_os_exec"],
        tags = ["manual"],
        translator = ":" + name + "_role_sys",
    )
    pretranslated_updates(
        name = name + "_updates_exec",
        delta = ":" + name + "_delta_os_exec",
        out_name = name + "/updates",
        pinned = ":" + name + "_fake_updates",
        tags = ["manual"],
    )
    translated_cryptex(
        name = name + "_cryptex_exec",
        apfs_tool = ":image_apfs_tool",
        delta = ":" + name + "_delta_sys_exec",
        image = ":" + name + "_aea_fixture",
        out_name = name + "/cryptex",
        role = "system_cryptex",
        tags = ["manual"],
        volume_uuid = "22222222-2222-2222-2222-222222222222",
    )
    translated_exec_proxy(
        name = name + "_cryptex_proxy",
        actual = ":" + name + "_cryptex_exec",
        tags = ["manual"],
    )
    translated_exec_proxy(
        name = name + "_updates_proxy",
        actual = ":" + name + "_updates_exec",
        tags = ["manual"],
    )

    _aea_decrypt_test(
        name = name + "_aea_inputs",
        target_under_test = ":" + name + "_aea_fixture_exec",
    )
    _exec_proxy_debug_test(
        name = name + "_aea_exec_debug",
        target_under_test = ":" + name + "_aea_fixture",
    )
    _exec_proxy_release_test(
        name = name + "_aea_exec_release",
        target_under_test = ":" + name + "_aea_fixture",
    )
    _exec_proxy_debug_test(
        name = name + "_cryptex_exec_debug",
        target_under_test = ":" + name + "_cryptex_proxy",
    )
    _exec_proxy_release_test(
        name = name + "_cryptex_exec_release",
        target_under_test = ":" + name + "_cryptex_proxy",
    )
    _exec_proxy_release_test(
        name = name + "_updates_exec_release",
        target_under_test = ":" + name + "_updates_proxy",
    )
    _delta_test(
        name = name + "_delta_actions",
        target_under_test = ":" + name + "_delta_sys_exec",
    )
    _cryptex_test(
        name = name + "_cryptex_actions",
        target_under_test = ":" + name + "_cryptex_exec",
    )
    _extract_runfiles_test(
        name = name + "_extract_runfiles",
        target_under_test = "//tools/install:translate_extract",
    )
    native.test_suite(
        name = name,
        tests = [
            name + "_aea_inputs",
            name + "_aea_exec_debug",
            name + "_aea_exec_release",
            name + "_cryptex_exec_debug",
            name + "_cryptex_exec_release",
            name + "_updates_exec_release",
            name + "_delta_actions",
            name + "_cryptex_actions",
            name + "_extract_runfiles",
        ],
    )
