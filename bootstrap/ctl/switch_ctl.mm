// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <stdio.h>
#include <string.h>

#include "bootstrap/ctl/ctl_display.h"
#include "bootstrap/ctl/ctl_hid.h"
#include "bootstrap/ctl/ctl_system.h"

namespace {
void usage(FILE *stream)
{
    fprintf(stream,
            "usage: switch-ctl <command> [args...]\n"
            "  tap <x> <y> [--hold-ms N] [--panel]\n"
            "  swipe <x0> <y0> <x1> <y1> [--ms N] [--steps N] [--panel]\n"
            "  touch down|move|up <id> [<x> <y>] [--panel] [--edge]\n"
            "  button home|lock|wake|power|volup|voldown|screenshot|capture [--hold-ms N] [--action click|down|up]\n"
            "  key <usage|name> [--mod M] [--hold-ms N] [--action click|down|up]\n"
            "  text \"<ascii>\" [--delay-ms N]\n"
            "  open <bundle_id>\n"
            "  container <bundle_id>\n"
            "  screenshot <path.png|-> [--rotate auto|none|90|180|270] [--source auto|render|scanout]\n"
            "  status\n");
}
}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(stderr);
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (strcmp(cmd, "tap") == 0)
        return switch_ctl_cmd_tap(argc - 2, argv + 2);
    if (strcmp(cmd, "swipe") == 0)
        return switch_ctl_cmd_swipe(argc - 2, argv + 2);
    if (strcmp(cmd, "touch") == 0)
        return switch_ctl_cmd_touch(argc - 2, argv + 2);
    if (strcmp(cmd, "button") == 0)
        return switch_ctl_cmd_button(argc - 2, argv + 2);
    if (strcmp(cmd, "key") == 0)
        return switch_ctl_cmd_key(argc - 2, argv + 2);
    if (strcmp(cmd, "text") == 0)
        return switch_ctl_cmd_text(argc - 2, argv + 2);
    if (strcmp(cmd, "open") == 0)
        return switch_ctl_cmd_open(argc - 2, argv + 2);
    if (strcmp(cmd, "container") == 0)
        return switch_ctl_cmd_container(argc - 2, argv + 2);
    if (strcmp(cmd, "screenshot") == 0)
        return switch_ctl_cmd_screenshot(argc - 2, argv + 2);
    if (strcmp(cmd, "status") == 0)
        return switch_ctl_cmd_status(argc - 2, argv + 2);
    fprintf(stderr, "switch-ctl: unknown command: %s\n", cmd);
    usage(stderr);
    return 2;
}
