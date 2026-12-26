"""XNU's security objects for each XNU config (DEVELOPMENT, RELEASE), in link order (make's security.filelist), and what
each one adds to its component's recipe: copts (conf/Makefile.*'s <object>_CFLAGS_ADD and _CWARNFLAGS_ADD),
includes (<object>_INCFLAGS, after the recipe's) and segments (the setsegname passes make runs on the object).
"gen:" sources are generated (MIG, iig, makesyscalls, newvers) in the component's object directory."""

DEVELOPMENT = struct(
    objects = [
        "security/mac_audit.c",
        "security/mac_base.c",
        "security/mac_data.c",
        "security/mac_label.c",
        "security/mac_necp.c",
        "security/mac_process.c",
        "security/mac_vfs.c",
        "security/mac_vfs_subr.c",
        "security/mac_skywalk.c",
        "security/mac_system.c",
        "security/mac_sysv_sem.c",
        "security/mac_sysv_shm.c",
        "security/mac_sysv_msg.c",
        "security/mac_posix_sem.c",
        "security/mac_posix_shm.c",
        "security/mac_socket.c",
        "security/mac_pipe.c",
        "security/mac_iokit.c",
        "security/mac_file.c",
        "security/mac_priv.c",
        "security/mac_pty.c",
        "security/mac_kext.c",
        "security/mac_mach.c",
    ],
    copts = {
        "security/mac_audit.c": ["-Wno-shorten-64-to-32"],
        "security/mac_base.c": ["-Wno-cast-align", "-Wno-shorten-64-to-32", "-Wno-sign-conversion"],
        "security/mac_mach.c": ["-Wno-sign-conversion"],
        "security/mac_process.c": ["-Wno-shorten-64-to-32"],
        "security/mac_vfs.c": ["-Wno-sign-conversion"],
        "security/mac_vfs_subr.c": ["-Wno-sign-conversion"],
    },
    includes = {},
    segments = {},
)

RELEASE = DEVELOPMENT
