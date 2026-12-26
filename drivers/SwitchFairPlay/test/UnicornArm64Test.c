#include <stdint.h>
#include <stdio.h>
#include <unicorn/unicorn.h>

static void code_hook(uc_engine *uc, uint64_t address, uint32_t size, void *user_data)
{
    (void)uc;
    (void)address;
    (void)size;
    int *hits = (int *)user_data;
    (*hits)++;
}

int main(void)
{
    unsigned int major = 0;
    unsigned int minor = 0;
    uc_version(&major, &minor);
    if (major != 2) {
        fprintf(stderr, "unexpected Unicorn major version %u.%u\n", major, minor);
        return 1;
    }

    uc_engine *uc = NULL;
    uc_err err = uc_open(UC_ARCH_ARM64, UC_MODE_ARM, &uc);
    if (err != UC_ERR_OK) {
        fprintf(stderr, "uc_open(ARM64) failed: %s\n", uc_strerror(err));
        return 1;
    }

    const uint64_t base = 0x100000;
    const uint32_t code[] = {
        0xd2824680u,  // mov x0, #0x1234
        0x91000400u,  // add x0, x0, #1
        0x8b000001u,  // add x1, x0, x0
    };
    err = uc_mem_map(uc, base, 0x4000, UC_PROT_ALL);
    if (err != UC_ERR_OK) {
        fprintf(stderr, "uc_mem_map failed: %s\n", uc_strerror(err));
        uc_close(uc);
        return 1;
    }
    err = uc_mem_write(uc, base, code, sizeof(code));
    if (err != UC_ERR_OK) {
        fprintf(stderr, "uc_mem_write failed: %s\n", uc_strerror(err));
        uc_close(uc);
        return 1;
    }

    int hits = 0;
    uc_hook hook = 0;
    err = uc_hook_add(uc, &hook, UC_HOOK_CODE, (void *)code_hook, &hits, base, base + sizeof(code) - 1);
    if (err != UC_ERR_OK) {
        fprintf(stderr, "uc_hook_add failed: %s\n", uc_strerror(err));
        uc_close(uc);
        return 1;
    }

    err = uc_emu_start(uc, base, base + sizeof(code), 0, 0);
    if (err != UC_ERR_OK) {
        fprintf(stderr, "uc_emu_start failed: %s\n", uc_strerror(err));
        uc_close(uc);
        return 1;
    }

    uint64_t x0 = 0;
    uint64_t x1 = 0;
    uc_reg_read(uc, UC_ARM64_REG_X0, &x0);
    uc_reg_read(uc, UC_ARM64_REG_X1, &x1);
    uc_close(uc);

    if (x0 != 0x1235 || x1 != 0x246a || hits != 3) {
        fprintf(stderr, "unexpected result: x0=0x%llx x1=0x%llx hits=%d\n", (unsigned long long)x0,
                (unsigned long long)x1, hits);
        return 1;
    }
    return 0;
}
