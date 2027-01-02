/* Host-only UEFI consoles. No block, network or reset services are installed. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "menu.h"
#include "menu_efi.h"
#include "menu_usb_mouse.h"
#include "../fastboot/fb_uefi_ext.h"

#define PLAN "0123456789abcdef0123456789abcdef0123456789abcdef0123456789ABCDEF"
#define ADDRESSES "10.0.2.15\r10.0.2.2\r"
#define NETWORK ADDRESSES PLAN "\r"
#define ERASE "J3\rERASE\rY\r"

static const struct qcom_macos_recovery_disk disk = {
    .nsid = 7, .sector = 512, .sectors = 134217728, .data_blocks = 12338688,
    .fingerprint = {0x12, 0xab, [31] = 0xcd}, .installed = 1, .model = u"NVMe Test Drive 64   "
};

static const struct qcom_macos_recovery_disk ufs = {
    .nsid = 0, .sector = 4096, .sectors = 16777219, .data_blocks = 12338688,
    .fingerprint = {0xef, 0x34}, .installed = 1, .model = u"Onboard Flash",
    .update_release = 8, .previous_release = 6, .ufs = 1
};

struct pointer_sample {
    int x, y, down;
};

static struct {
    const char *keys;
    size_t remaining, outputs, fail_output, length;
    char text[16384];
    int wait, fail_wait, clears, fail_clear;
    UINTN elapsed;
    int mouse, tablet, allocated, no_buffer, frames, fail_frame, patches;
    struct pointer_sample events[64];
    unsigned next, total;
    struct qcom_macos_recovery_choice choice;
} f;
static unsigned cases;

static EFI_STATUS read_key(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *in, EFI_INPUT_KEY *key) {
    assert(in);
    if (f.wait || f.next < f.total) return EFI_NOT_READY;
    if (!f.remaining) return EFI_DEVICE_ERROR;
    unsigned char ch = *f.keys++;
    --f.remaining;
    if (ch == 1 || ch == 2 || ch == SCAN_ESC) key->ScanCode = ch;
    else key->UnicodeChar = ch;
    return EFI_SUCCESS;
}

static EFI_STATUS wait_key(UINTN count, EFI_EVENT *event, UINTN *index) {
    assert(count == 1 && *event == &f && f.wait);
    f.wait = 0;
    *index = 0;
    return f.fail_wait ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS stall(UINTN delay) {
    assert(delay && f.wait);
    f.wait = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS clear_screen(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out) {
    assert(out);
    return ++f.clears == f.fail_clear ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS output(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out, CHAR16 *text) {
    assert(out && text);
    if (++f.outputs == f.fail_output) return EFI_DEVICE_ERROR;
    while (*text) {
        assert(*text < 128 && f.length + 1 < sizeof(f.text));
        f.text[f.length++] = (char)*text++;
    }
    f.text[f.length] = 0;
    return EFI_SUCCESS;
}

static EFI_SIMPLE_TEXT_INPUT_PROTOCOL in = {.ReadKeyStroke = read_key, .WaitForKey = &f};
static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL out = {.OutputString = output, .ClearScreen = clear_screen};
static EFI_BOOT_SERVICES services = {.WaitForEvent = wait_key, .Stall = stall};
static EFI_SYSTEM_TABLE table = {.ConIn = &in, .ConOut = &out, .BootServices = &services};

static void setup(const char *keys) {
    memset(&f, 0, sizeof(f));
    f.keys = keys;
    f.remaining = strlen(keys);
    memset(&f.choice, 0xa5, sizeof(f.choice));
}

static void expect(const struct qcom_macos_recovery_disk *target, int local, int mode) {
    ++cases;
    int valid = qcom_macos_recovery_menu(&table, target, local, &f.choice);
    assert(!f.allocated);
    assert(valid == (mode >= 0));
    if (valid) assert(!f.remaining && f.next == f.total);
    assert(f.choice.mode == (mode < 0 ? QCOM_MACOS_RECOVERY_EXIT : (UINT32)mode));
    if (mode != QCOM_MACOS_RECOVERY_TCP_INSTALL && mode != QCOM_MACOS_RECOVERY_TCP_UPDATE) {
        assert(!f.choice.local_ip[0] && !f.choice.peer_ip[0] && !f.choice.digest[0]);
    }
}

static void run(const char *keys, int mode) {
    setup(keys);
    expect(&disk, 1, mode);
}

static void test_menu(void) {
    setup("\r\033");  /* Enter alone cannot select either disk. */
    assert(!qcom_macos_recovery_select_disk(&table, &disk, &ufs) && !f.remaining);
    setup("\002\r");
    assert(qcom_macos_recovery_select_disk(&table, &disk, &ufs) == 1);
    assert(strstr(f.text, "[1] J3 NVMe  NSID 7") && strstr(f.text, "[2] UFS LUN 0"));
    assert(strstr(f.text, "NVMe Test Drive 64") && strstr(f.text, "Onboard Flash"));
    setup("2\r\n2\r");  /* A serial LF must not trigger Re-probe on the next page. */
    assert(qcom_macos_recovery_select_disk(&table, &disk, &ufs) == 2);
    expect(&ufs, 3, QCOM_MACOS_RECOVERY_CHECK);
    setup("1\r");
    assert(!qcom_macos_recovery_select_disk(&table, &ufs, &disk));
    assert(!qcom_macos_recovery_select_disk(&table, &disk, NULL));
    f.fail_output = 1;
    assert(!qcom_macos_recovery_select_disk(&table, &disk, &ufs));

    run("\r", QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "QcomMacos Recovery") && strstr(f.text, "> [1] Re-probe"));
    assert(strstr(f.text, "J3 NVMe    NSID 7    134217728 sectors x 512 B"));
    assert(strstr(f.text, "Model      NVMe Test Drive 64\r\n"));
    assert(strstr(f.text, "Capacity   64.00 GiB (68719476736 bytes)"));
    assert(strstr(f.text, "Est. Data  47.06 GiB (50539266048 bytes)"));
    assert(strstr(f.text, "Data LBA   35440640 - 134150143 (inclusive)"));
    assert(strstr(f.text, "Disk ID    12ab0000000000000000000000000000000000000000000000000000000000cd"));
    assert(strstr(f.text, "QcomMacos installation detected") && strstr(f.text, "Offline FAT"));
    run("\002\r", QCOM_MACOS_RECOVERY_CHECK);
    assert(f.clears == 2 && strstr(f.text, "> [2] Offline check (read-only)"));
    run("\001\r", QCOM_MACOS_RECOVERY_EXIT);
    run("\027", QCOM_MACOS_RECOVERY_EXIT);   /* EFI scan code 0x17. */
    run("\033", QCOM_MACOS_RECOVERY_EXIT);   /* Serial Escape. */
    run("0\n", QCOM_MACOS_RECOVERY_EXIT);
    run("39\r", QCOM_MACOS_RECOVERY_PROBE);

    setup("23456\002\r");
    expect(NULL, 1, QCOM_MACOS_RECOVERY_EXIT);
    assert(strstr(f.text, "No verified J3") && !strstr(f.text, "[2]") && !strstr(f.text, "[5]"));
    setup("3\r");
    expect(&disk, 0, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Offline files missing") && !strstr(f.text, "[3]"));
    assert(strstr(f.text, "[5] Wired install") && strstr(f.text, "[6] Wired update"));

    struct qcom_macos_recovery_disk fresh = disk;
    fresh.installed = 0;
    fresh.sector = 4096;
    fresh.sectors = 1ULL << 32;
    fresh.data_blocks = fresh.sectors - 4430080 - 8448;
    setup("46\r");
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "No verified QcomMacos installation") && !strstr(f.text, "[4]") &&
           !strstr(f.text, "[6]") && strstr(f.text, "4294967296 sectors x 4096 B"));
    assert(strstr(f.text, "16384.00 GiB") && strstr(f.text, "17574005833728 bytes"));
    assert(strstr(f.text, "Data LBA   4430080 - 4294958847 (inclusive)"));
    setup("3\r" ERASE);
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_INSTALL);
    fresh.sectors = UINT64_MAX;
    setup("3\r");
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_PROBE);
    fresh = disk;
    memset(fresh.fingerprint, 0, sizeof(fresh.fingerprint));
    setup("5\r");
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_PROBE);
    fresh = disk;
    fresh.data_blocks = fresh.sectors / 8 - 1;
    setup("8\r");
    expect(&fresh, 4, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "No verified J3"));
    fresh = disk;
    memcpy(fresh.model, u"A\r\n[8] \x0080", sizeof(u"A\r\n[8] \x0080"));
    setup("\r");
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Model      A???8? ?") && !strstr(f.text, "[8]"));
    for (unsigned i = 0; i < 41; ++i) fresh.model[i] = 'X';
    setup("\r");
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Model      XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX\r\n"));
    fresh.model[0] = 0;
    setup("\r");
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Model unavailable"));
    fresh.sectors = UINT64_MAX / fresh.sector;
    fresh.nsid = UINT32_MAX - 1;
    setup("\r");
    expect(&fresh, 1, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "17179869183.99 GiB (18446744073709551104 bytes)"));

    fresh = ufs;
    fresh.nsid = 1;
    setup("3\r");
    expect(&fresh, 3, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "No verified UFS LUN 0") && !strstr(f.text, "J3"));
    fresh = disk;
    fresh.ufs = 1;
    fresh.nsid = 0;
    setup("3\r");
    expect(&fresh, 3, QCOM_MACOS_RECOVERY_PROBE);
    fresh = ufs;
    fresh.ufs = 2;
    setup("3\r");
    expect(&fresh, 3, QCOM_MACOS_RECOVERY_PROBE);
    fresh.ufs = 0;
    setup("3\r");
    expect(&fresh, 3, QCOM_MACOS_RECOVERY_PROBE);
}

static void test_efi_rescue(void) {
    setup("3\r");
    expect(&disk, 2, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "EFI rescue") && strstr(f.text, "matching Data image"));
    assert(!strstr(f.text, "[3]") && !strstr(f.text, "Offline install") && !strstr(f.text, "Type ERASE"));
    setup("2\r");
    expect(&disk, 2, QCOM_MACOS_RECOVERY_CHECK);
    setup("\002\002\rJ3\rEFI\r"); /* Down from Check skips the unavailable install. */
    expect(&disk, 2, QCOM_MACOS_RECOVERY_REPAIR);
    assert(strstr(f.text, "> [4] Offline repair") && !strstr(f.text, "[3]"));
    setup("5\r" NETWORK ERASE);
    expect(&disk, 2, QCOM_MACOS_RECOVERY_TCP_INSTALL);
    setup("6\r" NETWORK "J3\rEFI\r");
    expect(&disk, 2, QCOM_MACOS_RECOVERY_TCP_UPDATE);

    struct qcom_macos_recovery_disk fresh = disk;
    fresh.installed = 0;
    setup("2\r");
    expect(&fresh, 2, QCOM_MACOS_RECOVERY_CHECK);
    assert(!strstr(f.text, "[3]") && !strstr(f.text, "[4]") && !strstr(f.text, "[6]"));
    assert(strstr(f.text, "[5] Wired install"));
    setup("23456\002\r");
    expect(NULL, 2, QCOM_MACOS_RECOVERY_EXIT);
    assert(!strstr(f.text, "[2]") && !strstr(f.text, "[5]"));
}

static void test_onboard(void) {
    struct qcom_macos_recovery_disk fresh = disk;
    fresh.installed = 0;
    setup("2\r");
    expect(&fresh, 3, QCOM_MACOS_RECOVERY_CHECK);
    assert(strstr(f.text, "on-board APFS") && strstr(f.text, "[3] Offline install") &&
           !strstr(f.text, "[4]") && !strstr(f.text, "[7]") && !strstr(f.text, "[8]"));
    setup("3\r" ERASE);
    expect(&fresh, 3, QCOM_MACOS_RECOVERY_INSTALL);
    setup("7\r");
    expect(&fresh, 3, QCOM_MACOS_RECOVERY_PROBE);
    setup("4\rJ3\rEFI\r");
    expect(&disk, 3, QCOM_MACOS_RECOVERY_REPAIR);
    assert(strstr(f.text, "[2] Offline check") && strstr(f.text, "[3] Offline install") &&
           strstr(f.text, "[7] RAM volume lab") && !strstr(f.text, "[8]"));
    setup("7\r\nj3\r\nlab\r");
    expect(&disk, 3, QCOM_MACOS_RECOVERY_LAB);
    assert(strstr(f.text, "J3 stays read-only") && strstr(f.text, "Type LAB > ") &&
           !strstr(f.text, "Type ERASE") && !strstr(f.text, "Type EFI"));
    setup("7\rJ3\rEFI\r0\r");
    expect(&disk, 3, QCOM_MACOS_RECOVERY_EXIT);
    setup("7\rJ3\r\0332\r");
    expect(&disk, 3, QCOM_MACOS_RECOVERY_CHECK);
    for (int local = 0; local <= 2; ++local) {
        setup("78\r");
        expect(&disk, local, QCOM_MACOS_RECOVERY_PROBE);
        assert(!strstr(f.text, "[7]") && !strstr(f.text, "[8]"));
    }
    for (int local = 3; local <= 4; ++local) {
        setup("2345678\002\r");
        expect(NULL, local, QCOM_MACOS_RECOVERY_EXIT);
        assert(strstr(f.text, "No verified J3") && !strstr(f.text, "[7]") && !strstr(f.text, "[8]"));
    }

    setup("8\r\nj3\r\nfinish\r");
    expect(&fresh, 4, QCOM_MACOS_RECOVERY_FINISH);
    assert(strstr(f.text, "Data ready") && strstr(f.text, "Type FINISH > ") &&
           strstr(f.text, "publish both GPTs and the log") && strstr(f.text, "System and Data will be preserved"));
    setup("34567\r");
    expect(&disk, 4, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "[2] Offline check") && strstr(f.text, "[8] Finish installation") &&
           !strstr(f.text, "[3]") && !strstr(f.text, "[4]") && !strstr(f.text, "[5]") &&
           !strstr(f.text, "[6]") && !strstr(f.text, "[7]") && !strstr(f.text, "TCP4"));
    setup("\002\002\rJ3\rFINISH\r");
    expect(&disk, 4, QCOM_MACOS_RECOVERY_FINISH);
    setup("8\rJ3\rFINISH!\r0\r");
    expect(&disk, 4, QCOM_MACOS_RECOVERY_EXIT);
    setup("8\rJ3\r\r0\r");
    expect(&disk, 4, QCOM_MACOS_RECOVERY_EXIT);
    setup("8\rJ3\rERASE\r2\r");
    expect(&disk, 4, QCOM_MACOS_RECOVERY_CHECK);
    setup("8\rJ3\rFINIS\0330\r");
    expect(&disk, 4, QCOM_MACOS_RECOVERY_EXIT);

    setup("3\r\nuFs0\r\nerase\r\ny\r");
    expect(&ufs, 3, QCOM_MACOS_RECOVERY_INSTALL);
    assert(strstr(f.text, "UFS LUN 0    16777219 sectors x 4096 B") &&
           strstr(f.text, "Data LBA   4430080 - 16768767 (inclusive)"));
    assert(strstr(f.text, "Erasing UFS LUN 0") && strstr(f.text, "Type UFS0") &&
           strstr(f.text, "Erase UFS LUN 0 and install now?") && !strstr(f.text, "NSID") &&
           !strstr(f.text, "J3") && strstr(f.text, "TCP4 (54572)"));
    setup("5679UR\r");
    expect(&ufs, 3, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "[5]") && strstr(f.text, "[6]") && !strstr(f.text, "[7]") &&
           !strstr(f.text, "[9]") && !strstr(f.text, "[U]") && !strstr(f.text, "[R]"));
    setup("23456789UR\r");
    expect(&ufs, 0, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Offline media unavailable") && strstr(f.text, "TCP4") &&
           !strstr(f.text, "[2]") && !strstr(f.text, "[3]") && !strstr(f.text, "[4]"));
    struct qcom_macos_recovery_disk blocked = ufs;
    blocked.slot_media = 1;
    for (int pending = 0; pending <= 1; ++pending) {
        blocked.recovery_pending = pending;
        setup("23456789UR\r");
        expect(&blocked, QCOM_MACOS_MEDIA_INCOMPATIBLE, QCOM_MACOS_RECOVERY_PROBE);
        assert(strstr(f.text, "UFS LUN 0 cannot use legacy J3 or dual-slot (A/B) media") &&
               strstr(f.text, "single-slot universal install or repair USB") &&
               !strstr(f.text, "Unfinished job") && !strstr(f.text, "A/B preflight"));
        assert(!strstr(f.text, "[2]") && !strstr(f.text, "[3]") && !strstr(f.text, "[4]") &&
               !strstr(f.text, "[8]") && !strstr(f.text, "[U]") && !strstr(f.text, "[R]"));
    }
    setup("9\rUFS0\rRESET\rY\r");
    expect(&ufs, QCOM_MACOS_RESET_ALLOWED, QCOM_MACOS_RECOVERY_RESET_DATA);
    assert(strstr(f.text, "Erase all UFS Data") && !strstr(f.text, "J3") &&
           !strstr(f.text, "[5]") && !strstr(f.text, "[6]"));
    setup("9\rUFS0\rRESET\rY\r");
    expect(&ufs, QCOM_MACOS_RESET_RETRY, QCOM_MACOS_RECOVERY_RESET_DATA);
    setup("8\rUFS0\rFINISH\r");
    expect(&ufs, QCOM_MACOS_RESET_READY, QCOM_MACOS_RECOVERY_FINISH);
    assert(strstr(f.text, "Finish Data reset") && !strstr(f.text, "J3"));
    setup("289\r");
    expect(&ufs, QCOM_MACOS_RESET_BLOCKED, QCOM_MACOS_RECOVERY_PROBE);
    assert(!strstr(f.text, "[9]") && !strstr(f.text, "[8]"));
    setup("4\rufs0\refi\r");
    expect(&ufs, 2, QCOM_MACOS_RECOVERY_REPAIR);
    assert(!strstr(f.text, "[3]") && !strstr(f.text, "J3"));
    setup("8\rufs0\rfinish\r");
    expect(&ufs, 4, QCOM_MACOS_RECOVERY_FINISH);
    assert(strstr(f.text, "Data ready on UFS LUN 0") && !strstr(f.text, "[3]") &&
           !strstr(f.text, "[4]") && !strstr(f.text, "J3"));
    setup("3\rJ3\r0\r");
    expect(&ufs, 3, QCOM_MACOS_RECOVERY_EXIT);
    assert(strstr(f.text, "Not confirmed.") && !strstr(f.text, "Type ERASE"));
    run("3\rUFS0\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    assert(!strstr(f.text, "Type ERASE"));
}

static void test_approval(void) {
    run("3\r" ERASE, QCOM_MACOS_RECOVERY_INSTALL);
    const char *warning = strstr(f.text, "destroys all partitions");
    const char *select = strstr(f.text, "Type J3");
    const char *approve = strstr(f.text, "Type ERASE");
    const char *final = strstr(f.text, "[y/N]");
    assert(warning && select && approve && final && warning < select && select < approve && approve < final);
    run("3\r\nj3\r\nerase\r\ny\r", QCOM_MACOS_RECOVERY_INSTALL);
    run("4\rj3\refi\r", QCOM_MACOS_RECOVERY_REPAIR);
    assert(strstr(f.text, "Only EFI will be rewritten") && !strstr(f.text, "Type ERASE"));
    run("3\r\033\r", QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Cancelled. No changes made."));
    run("3\rJ3\r\0270\r", QCOM_MACOS_RECOVERY_EXIT);
    run("3\rJ3\r\027\n", QCOM_MACOS_RECOVERY_PROBE);
    run("3\rJ3\rERASE\r\0332\r", QCOM_MACOS_RECOVERY_CHECK);
    run("3\rJ2\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("3\rJ3\rERASE!\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("3\rJ3\rERASE\r\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("3\rJ3\rERASE\rN\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("4\rJ3\rERASE\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    assert(strstr(f.text, "Not confirmed. No changes made."));
}

static void test_wired(void) {
    setup("5\r" NETWORK ERASE);
    expect(&disk, 0, QCOM_MACOS_RECOVERY_TCP_INSTALL);
    assert(!memcmp(f.choice.local_ip, u"10.0.2.15", sizeof(u"10.0.2.15")));
    assert(!memcmp(f.choice.peer_ip, u"10.0.2.2", sizeof(u"10.0.2.2")));
    assert(!memcmp(f.choice.digest, u"" PLAN, sizeof(f.choice.digest)));
    assert(strstr(f.text, "10.0.2.2 -> 10.0.2.15") && strstr(f.text, "Plan       " PLAN));
    assert(strstr(f.text, "--storage nvme --disk 512:134217728:12ab"));
    run("6\n10.0.2.16\b5\n10.0.2.3\1772\n" PLAN "\nj3\nefi\n", QCOM_MACOS_RECOVERY_TCP_UPDATE);
    assert(strstr(f.text, "10.0.2.2 -> 10.0.2.15") && strstr(f.text, "Confirm EFI only"));
    run("5\r10.0.2.256\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("5\r192.168.100.1000\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("5\r10.0.2.15\r10.0.2.15\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("6\r" ADDRESSES "abc\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("6\r" ADDRESSES PLAN "\bg\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    run("6\r" ADDRESSES PLAN "f\r0\r", QCOM_MACOS_RECOVERY_EXIT);
    assert(strstr(f.text, "64-digit hexadecimal"));
    run("5\r" NETWORK "J3\rERASE\r\0334\rJ3\rEFI\r", QCOM_MACOS_RECOVERY_REPAIR);
    run("6\r" ADDRESSES "\0330\r", QCOM_MACOS_RECOVERY_EXIT);

    setup("5\r" NETWORK "UFS0\rERASE\rY\r");
    expect(&ufs, 0, QCOM_MACOS_RECOVERY_TCP_INSTALL);
    assert(strstr(f.text, "--storage ufs --disk 4096:16777219:ef34") &&
           strstr(f.text, "Type UFS0") && strstr(f.text, "Erase UFS LUN 0 and install now?") &&
           !strstr(f.text, "J3"));
    setup("6\r" NETWORK "UFS0\rEFI\r");
    expect(&ufs, 3, QCOM_MACOS_RECOVERY_TCP_UPDATE);
    assert(strstr(f.text, "Wired update/repair") && strstr(f.text, "Confirm EFI only") &&
           !strstr(f.text, "Type ERASE"));
    setup("5\r" NETWORK "J3\r0\r");
    expect(&ufs, 0, QCOM_MACOS_RECOVERY_EXIT);
    assert(strstr(f.text, "Not confirmed") && !strstr(f.text, "Type ERASE"));
    struct qcom_macos_recovery_disk retry = ufs;
    retry.installed = 0;
    retry.recovery_pending = 1;
    setup("5\r" NETWORK "UFS0\rERASE\rY\r");
    expect(&retry, 0, QCOM_MACOS_RECOVERY_TCP_INSTALL);
    assert(strstr(f.text, "unfinished job") && !strstr(f.text, "[6]"));
    retry.installed = 1;
    setup("6\r");
    expect(&retry, 3, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "[5]") && !strstr(f.text, "[6]"));
    struct qcom_macos_recovery_disk slots = disk;
    slots.slot_disk = 1;
    setup("56\r");
    expect(&slots, 0, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "A/B target") && !strstr(f.text, "[5]") && !strstr(f.text, "[6]"));
    slots.slot_disk = 0;
    slots.active_release = 42;
    setup("56\r");
    expect(&slots, 2, QCOM_MACOS_RECOVERY_PROBE);
    assert(!strstr(f.text, "[5]") && !strstr(f.text, "[6]"));
}

static void test_console_failures(void) {
    setup("\r");
    f.wait = 1;
    expect(&disk, 1, QCOM_MACOS_RECOVERY_PROBE);
    assert(!f.wait);
    setup("\r");
    f.wait = f.fail_wait = 1;
    expect(&disk, 1, -1);
    setup("3\r" ERASE);
    f.fail_clear = 3; /* Confirmation screen. */
    expect(&disk, 1, -1);
    in.WaitForKey = NULL;
    out.ClearScreen = NULL;
    setup("2\r");
    f.wait = 1;
    expect(&disk, 1, QCOM_MACOS_RECOVERY_CHECK);
    assert(!f.wait);
    in.WaitForKey = &f;
    out.ClearScreen = clear_screen;
    table.ConIn = NULL;
    run("3\r" ERASE, -1);
    table.ConIn = &in;
    table.ConOut = NULL;
    run("3\r" ERASE, -1);
    table.ConOut = &out;
    assert(!qcom_macos_recovery_menu(&table, &disk, 1, NULL));
}

/* A BLT-only display and a padded direct framebuffer share the same surface. */
static UINT32 video[480][644];
static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION info;
static EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE mode;
static EFI_GRAPHICS_OUTPUT_PROTOCOL gop;

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN size, void **buffer) {
    assert(type == EfiLoaderData && !f.allocated);
    if (f.no_buffer) return EFI_OUT_OF_RESOURCES;
    *buffer = malloc(size);
    assert(*buffer);
    f.allocated = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS release(void *buffer) {
    assert(buffer && f.allocated);
    free(buffer);
    f.allocated = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS blt(EFI_GRAPHICS_OUTPUT_PROTOCOL *display, UINT32 *pixels, UINT32 op,
                      UINTN sx, UINTN sy, UINTN x, UINTN y, UINTN w, UINTN h, UINTN delta) {
    assert(display == &gop && op == MENU_BLT_BUFFER_TO_VIDEO && !sx && !sy);
    assert(x + w <= info.HorizontalResolution && y + h <= info.VerticalResolution);
    assert(delta >= w * sizeof(UINT32) && !(delta % sizeof(UINT32)));
    if (w == info.HorizontalResolution && h == info.VerticalResolution) {
        if (++f.frames == f.fail_frame) return EFI_DEVICE_ERROR;
    } else {
        ++f.patches;
    }
    for (UINTN row = 0; row < h; ++row)
        memcpy(&video[y + row][x], pixels + row * delta / sizeof(UINT32), w * sizeof(UINT32));
    return EFI_SUCCESS;
}

static EFI_STATUS movement(struct menu_pointer *mouse, struct menu_pointer_state *state) {
    assert(mouse && f.mouse);
    if (f.next == f.total) return EFI_NOT_READY;
    struct pointer_sample prior = f.next ? f.events[f.next - 1] : (struct pointer_sample){320, 240, 0};
    struct pointer_sample sample = f.events[f.next++];
    state->x = sample.x - prior.x;
    state->y = sample.y - prior.y;
    state->left = sample.down;
    return EFI_SUCCESS;
}

static EFI_STATUS touch(struct menu_absolute *tablet, struct menu_absolute_state *state) {
    assert(tablet && f.tablet);
    if (f.next == f.total) return EFI_NOT_READY;
    struct pointer_sample sample = f.events[f.next++];
    state->x = tablet->mode->min_x + sample.x;
    state->y = tablet->mode->min_y + sample.y;
    state->buttons = sample.down;
    return EFI_SUCCESS;
}

static struct menu_pointer mouse = {.get_state = movement, .wait = &mouse};
static struct menu_absolute_mode bounds = {.min_x = 10, .min_y = 20, .max_x = 649, .max_y = 499};
static struct menu_absolute tablet = {.get_state = touch, .wait = &tablet, .mode = &bounds};

static EFI_STATUS locate(EFI_GUID *id, void *registration, void **protocol) {
    assert(!registration);
    if (guid_eq(id, &gEfiGraphicsOutputProtocolGuid)) *protocol = &gop;
    else if (guid_eq(id, &menu_pointer_guid) && f.mouse) *protocol = &mouse;
    else if (guid_eq(id, &menu_absolute_guid) && f.tablet) *protocol = &tablet;
    else return EFI_NOT_FOUND;
    return EFI_SUCCESS;
}

static EFI_STATUS wait_input(UINTN count, EFI_EVENT *events, UINTN *index) {
    assert(count == (UINTN)(!!table.ConIn + f.mouse + f.tablet));
    if (table.ConIn && f.next == f.total && f.remaining) {
        *index = 0;
        return EFI_SUCCESS;
    }
    if (f.next == f.total) return EFI_DEVICE_ERROR;
    *index = !!table.ConIn;
    assert(events[*index] == (f.mouse ? (void *)&mouse : (void *)&tablet));
    return EFI_SUCCESS;
}

static void graphics(const char *keys) {
    setup(keys ? keys : "");
    table.ConIn = keys ? &in : NULL;
    services.AllocatePool = allocate;
    services.FreePool = release;
    services.LocateProtocol = locate;
    services.WaitForEvent = wait_input;
    memset(video, 0xcd, sizeof(video));
    info = (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION){
        .HorizontalResolution = 640, .VerticalResolution = 480, .PixelFormat = 3, .PixelsPerScanLine = 644
    };
    mode = (EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE){.Info = &info, .SizeOfInfo = sizeof(info)};
    gop = (EFI_GRAPHICS_OUTPUT_PROTOCOL){.Blt = blt, .Mode = &mode};
}

static void point(int x, int y, int down) {
    assert(f.total < sizeof(f.events) / sizeof(f.events[0]));
    f.events[f.total++] = (struct pointer_sample){2 * x, 2 * y, down};
}

static void click(int x, int y) {
    point(x, y, 1);
    point(x, y, 0);
}

static EFI_STATUS result_stall(UINTN delay) {
    f.elapsed += delay;
    assert(delay && f.elapsed <= 5000000);
    return EFI_SUCCESS;
}

static void test_result(void) {
    EFI_BOOT_SERVICES saved = services;
    services.Stall = result_stall;
    setup("\n");  /* Trailing LF from the last confirmation must not dismiss the result. */
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_FINISH, 4, EFI_SUCCESS);
    assert(f.elapsed == 4000000 && strstr(f.text, "Remove the recovery drive and boot from J3"));
    assert(!strstr(f.text, "Q8B result "));
    setup("\r");
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_FINISH, QCOM_MACOS_RESET_READY, EFI_SUCCESS);
    assert(!f.elapsed && !f.remaining && strstr(f.text, "Finish Data reset") &&
           strstr(f.text, "new Data volume") && !strstr(f.text, "Remove"));
    setup("\027");
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_CHECK, QCOM_MACOS_RESET_READY, EFI_SUCCESS);
    assert(!f.elapsed && !f.remaining && strstr(f.text, "Reopen Reset Data and select Finish"));
    setup("\033");
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_CHECK, 4, EFI_SUCCESS);
    assert(!f.elapsed && !f.remaining && strstr(f.text, "Keep USB attached"));
    setup("\r");
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_EXIT, 1, EFI_SUCCESS);
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_PROBE, 1, EFI_SUCCESS);
    assert(!f.elapsed && !f.outputs && f.remaining == 1);

    setup("8\rUFS0\rFINISH\r");
    expect(&ufs, 4, QCOM_MACOS_RECOVERY_FINISH);
    setup("\r");
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_FINISH, 4, EFI_SUCCESS);
    assert(strstr(f.text, "boot from UFS LUN 0") && !strstr(f.text, "J3"));
    setup("2\r");
    expect(&ufs, 3, QCOM_MACOS_RECOVERY_CHECK);
    setup("\r");
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_CHECK, 3, EFI_DEVICE_ERROR);
    assert(strstr(f.text, "re-probe UFS LUN 0") && !strstr(f.text, "J3"));

    graphics(NULL);
    f.tablet = 1;
    click(32, 228);
    qcom_macos_recovery_result(&table, QCOM_MACOS_RECOVERY_REVERT_SLOT, 3, EFI_DEVICE_ERROR);
    assert(f.frames == 1 && f.next == f.total && !f.allocated && f.elapsed < 4000000);
    assert(strstr(f.text, "Failed") && strstr(f.text, "EFI status 9223372036854775815") &&
           strstr(f.text, "Run Offline check"));
    services = saved;
    table.ConIn = &in;
}

static void test_graphics(void) {
    EFI_BOOT_SERVICES saved = services;
    graphics(NULL);
    f.mouse = 1;
    click(54, 135);
    click(259, 228);
    assert(qcom_macos_recovery_select_disk(&table, &disk, &ufs) == 2);
    assert(f.frames == 2 && f.next == f.total && !f.allocated);
    graphics(NULL);
    f.tablet = 1;
    click(54, 70);
    click(259, 228);
    assert(qcom_macos_recovery_select_disk(&table, &disk, &ufs) == 1 && !f.allocated);
    graphics(NULL);
    f.tablet = 1;
    click(54, 145);  /* UFS Offline repair */
    click(259, 228);
    click(202, 178); /* U */
    click(132, 193); /* F */
    click(76, 193);  /* S */
    click(270, 163); /* 0 */
    click(259, 228);
    click(90, 178);  /* E */
    click(132, 193); /* F */
    click(230, 178); /* I */
    click(259, 228);
    expect(&ufs, 3, QCOM_MACOS_RECOVERY_REPAIR);
    assert(strstr(f.text, "Type UFS0 > UFS0") && strstr(f.text, "Type EFI > EFI"));

    graphics("3\r" ERASE);
    expect(&disk, 1, QCOM_MACOS_RECOVERY_INSTALL);
    assert(f.frames > 10 && !f.patches && video[0][0] != 0xcdcdcdcd);
    graphics("6\r" NETWORK "J3\rEFI\r");
    info.HorizontalResolution = 320;
    info.VerticalResolution = 240;
    expect(&disk, 1, QCOM_MACOS_RECOVERY_TCP_UPDATE);
    assert(f.frames > 64 && video[239][319] != 0xcdcdcdcd && video[239][320] == 0xcdcdcdcd);
    graphics("2\r");
    info.HorizontalResolution = 319;
    expect(&disk, 3, QCOM_MACOS_RECOVERY_CHECK);
    assert(!f.frames);
    graphics("2\r");
    f.no_buffer = 1;
    expect(&disk, 3, QCOM_MACOS_RECOVERY_CHECK);
    assert(!f.frames);
    graphics("2\r");
    f.fail_frame = 1;
    expect(&disk, 3, QCOM_MACOS_RECOVERY_CHECK);
    assert(f.frames == 1);
    graphics("8\rJ3\rFINISH\r");
    f.fail_frame = 6;
    expect(&disk, 4, -1);
    graphics(NULL);
    expect(&disk, 4, -1);
    assert(f.frames == 1 && strstr(f.text, "needs a keyboard"));

    UINT32 bgr = 0;
    for (unsigned format = 0; format <= 1; ++format) {
        graphics("\r");
        gop.Blt = NULL;
        info.PixelFormat = format;
        mode.FrameBufferBase = (uintptr_t)video;
        mode.FrameBufferSize = sizeof(video);
        expect(&disk, 3, QCOM_MACOS_RECOVERY_PROBE);
        for (unsigned y = 0; y < 480; ++y)
            for (unsigned x = 640; x < 644; ++x) assert(video[y][x] == 0xcdcdcdcd);
        assert(video[0][0] != 0xcdcdcdcd);
        if (!format) bgr = video[0][0];
        else assert(video[0][0] == ((bgr >> 16) | (bgr & 0xff00) | ((bgr & 255) << 16)));
    }
    graphics("2\r");
    gop.Blt = NULL;
    info.PixelFormat = 1;
    mode.FrameBufferBase = (uintptr_t)video;
    mode.FrameBufferSize = sizeof(video) - 1;
    expect(&disk, 3, QCOM_MACOS_RECOVERY_CHECK);
    assert(video[0][0] == 0xcdcdcdcd);

    struct menu_pointer_mode resolution = {.resolution_x = 4, .resolution_y = 4, .left = 1};
    mouse.mode = &resolution;
    graphics(NULL);
    f.mouse = 1;
    click(54, 116);  /* Offline check */
    click(259, 228);
    expect(&disk, 3, QCOM_MACOS_RECOVERY_CHECK);
    assert(f.frames == 2 && f.patches > 2);
    mouse.mode = NULL;
    graphics("\r");
    f.mouse = 1;
    point(54, 129, 1);  /* A drag off Install and back cancels the click. */
    point(319, 239, 1);
    point(54, 129, 0);
    expect(&disk, 3, QCOM_MACOS_RECOVERY_PROBE);
    graphics(NULL);
    f.mouse = 1;
    click(54, 129);
    click(259, 228);
    click(259, 228);  /* Empty J3 is rejected. */
    click(259, 228);
    expect(&disk, 3, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Not confirmed.") && !strstr(f.text, "Type ERASE"));
    graphics(NULL);
    f.mouse = 1;
    click(54, 129);
    click(259, 228);
    click(32, 228);  /* Esc */
    click(32, 228);
    expect(&disk, 3, QCOM_MACOS_RECOVERY_EXIT);
    assert(strstr(f.text, "Cancelled."));
    graphics(NULL);
    f.tablet = 1;
    click(54, 154);  /* Finish */
    click(259, 228);
    click(216, 193); /* J */
    click(76, 163);  /* 3 */
    click(259, 228);
    click(132, 193); /* F */
    click(230, 178); /* I */
    click(216, 208); /* N */
    click(230, 178); /* I */
    click(76, 193);  /* S */
    click(188, 193); /* H */
    click(259, 228);
    expect(&disk, 4, QCOM_MACOS_RECOVERY_FINISH);
    assert(strstr(f.text, "Type J3 > J3") && strstr(f.text, "Type FINISH > FINISH"));
    graphics(NULL);
    f.tablet = 1;
    click(54, 131);  /* Exit on a machine without a target. */
    click(259, 228);
    expect(NULL, 3, QCOM_MACOS_RECOVERY_EXIT);
    graphics(NULL);
    f.mouse = 1;
    click(54, 129);
    click(259, 228);
    point(216, 193, 1);  /* Interrupted before release. */
    expect(&disk, 3, -1);
    assert(!strstr(f.text, "Type J3 > J"));
    graphics("8\rJ3\rFINISH\r");
    f.fail_clear = 4;  /* Closing the graphical confirmation page. */
    expect(&disk, 4, -1);
    services = saved;
    table.ConIn = &in;
}

/* Every prefix of a write flow and every failed output, including the
 * final echo, must leave the caller with a cleared non-writing choice. */
static void interrupted(const char *keys, int local, int mode) {
    setup(keys);
    expect(&disk, local, mode);
    size_t outputs = f.outputs;
    for (size_t i = 0; i < strlen(keys); ++i) {
        setup(keys);
        f.remaining = i;
        expect(&disk, local, -1);
    }
    for (size_t i = 1; i <= outputs; ++i) {
        setup(keys);
        f.fail_output = i;
        expect(&disk, local, -1);
    }
}

static struct {
    struct menu_usb_io io;
    UINT32 owner;
    UINT8 protocol, mode, report;
    unsigned controls, allocations;
    int detached;
} hid;

static EFI_STATUS hid_handles(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                              UINTN *count, EFI_HANDLE **handles) {
    assert(type == ByProtocol && !key && guid_eq(guid, &gEfiUsbIoProtocolGuid));
    *count = 1;
    *handles = malloc(sizeof(EFI_HANDLE));
    (*handles)[0] = &hid;
    ++hid.allocations;
    return EFI_SUCCESS;
}

static EFI_STATUS hid_free(void *data) {
    assert(data && hid.allocations);
    --hid.allocations;
    free(data);
    return EFI_SUCCESS;
}

static EFI_STATUS hid_interface(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    assert(handle == &hid && guid_eq(guid, &gEfiUsbIoProtocolGuid));
    if (hid.detached) return EFI_NOT_FOUND;
    *out = &hid.io;
    return EFI_SUCCESS;
}

static EFI_STATUS hid_owners(EFI_HANDLE handle, EFI_GUID *guid, struct menu_usb_owner **entries, UINTN *count) {
    assert(handle == &hid && guid_eq(guid, &gEfiUsbIoProtocolGuid));
    *entries = calloc(1, sizeof(**entries));
    (*entries)->attributes = hid.owner;
    *count = 1;
    ++hid.allocations;
    return EFI_SUCCESS;
}

static EFI_STATUS hid_descriptor(struct menu_usb_io *io, struct menu_usb_interface *desc) {
    assert(io == &hid.io);
    *desc = (struct menu_usb_interface){9, 4, 3, 0, 1, 3, 1, hid.protocol, 0};
    return EFI_SUCCESS;
}

static EFI_STATUS hid_control(struct menu_usb_io *io, struct menu_usb_request *req, UINT32 direction,
                              UINT32 timeout, void *data, UINTN size, UINT32 *result) {
    assert(io == &hid.io && req->index == 3 && timeout == 50 && req->length == size);
    ++hid.controls;
    *result = 0;
    if (req->request == 11) {
        assert(!size && !data && direction == 2 && req->type == 0x21 && req->value <= 1);
        hid.mode = req->value;
    } else {
        assert(data && direction == 0 && req->type == 0xa1);
        if (req->request == 3) {
            assert(size == 1 && !req->value);
            *(UINT8 *)data = hid.mode;
        } else {
            assert(!hid.mode && req->request == 1 && req->value == 256 && size == 3);
            *(UINT8 *)data = hid.report;
        }
    }
    return EFI_SUCCESS;
}

static void test_boot_mouse(void) {
    EFI_BOOT_SERVICES bs = {.HandleProtocol = hid_interface, .OpenProtocolInformation = (void *)hid_owners,
                            .LocateHandleBuffer = hid_handles, .Stall = stall, .FreePool = hid_free};
    struct menu_usb_mouse input = {0};
    hid.io.control = hid_control;
    hid.io.interface_descriptor = hid_descriptor;
    hid.protocol = 1; /* Never send a mouse request to a keyboard. */
    mouse_discover(&input, &bs);
    assert(!input.io && !hid.controls && !hid.allocations);
    hid.protocol = 2;
    hid.owner = 0x10;
    mouse_discover(&input, &bs);
    assert(!input.io && !hid.controls && !hid.allocations);
    hid.owner = 0;
    hid.mode = 1;
    hid.report = 0xff;
    mouse_discover(&input, &bs);
    assert(!input.io && hid.mode == 1 && hid.controls == 4 && !hid.allocations);
    hid.report = 1;
    mouse_discover(&input, &bs);
    assert(input.io == &hid.io && !hid.mode && input.await_release && !hid.allocations);
    mouse_release(&input);
    assert(!input.io && hid.mode == 1);
    hid.mode = 0;
    hid.report = 0;
    mouse_discover(&input, &bs);
    assert(input.io == &hid.io && !input.await_release && !hid.allocations);
    hid.detached = 1;
    unsigned before = hid.controls;
    UINT8 report[3];
    assert(!mouse_report(&input, report));
    mouse_release(&input);
    assert(!input.io && hid.controls == before);
}

int main(void) {
    test_boot_mouse();
    test_menu();
    test_efi_rescue();
    test_onboard();
    test_approval();
    test_wired();
    test_console_failures();
    test_result();
    test_graphics();
    interrupted("3\r" ERASE, 1, QCOM_MACOS_RECOVERY_INSTALL);
    interrupted("3\r" ERASE, 3, QCOM_MACOS_RECOVERY_INSTALL);
    interrupted("4\rJ3\rEFI\r", 1, QCOM_MACOS_RECOVERY_REPAIR);
    interrupted("5\r" NETWORK ERASE, 1, QCOM_MACOS_RECOVERY_TCP_INSTALL);
    interrupted("6\r" NETWORK "J3\rEFI\r", 1, QCOM_MACOS_RECOVERY_TCP_UPDATE);
    interrupted("7\rJ3\rLAB\r", 3, QCOM_MACOS_RECOVERY_LAB);
    interrupted("8\rJ3\rFINISH\r", 4, QCOM_MACOS_RECOVERY_FINISH);
    interrupted("9\rJ3\rRESET\rY\r", QCOM_MACOS_RESET_ALLOWED, QCOM_MACOS_RECOVERY_RESET_DATA);
    interrupted("8\rJ3\rFINISH\r", QCOM_MACOS_RESET_READY, QCOM_MACOS_RECOVERY_FINISH);
    struct qcom_macos_recovery_disk slots = disk;
    slots.active_release = 7;
    slots.previous_release = 6;
    slots.update_release = UINT64_MAX;
    setup("U\rJ3\rUPDATE\r");
    expect(&slots, 2, QCOM_MACOS_RECOVERY_UPDATE_SLOT);
    assert(strstr(f.text, "Boot version 7 -> 18446744073709551615"));
    setup("r\rJ3\rREVERT\r");
    expect(&slots, 3, QCOM_MACOS_RECOVERY_REVERT_SLOT);
    assert(strstr(f.text, "Boot version 7 -> 6"));
    setup("UR\r");
    expect(&slots, 4, QCOM_MACOS_RECOVERY_PROBE);
    setup("UR\r");
    expect(&slots, QCOM_MACOS_RESET_ALLOWED, QCOM_MACOS_RECOVERY_PROBE);
    slots.trial_pending = 1;
    slots.slot_media = 1;
    setup("4\rJ3\rEFI\r");
    expect(&slots, 2, QCOM_MACOS_RECOVERY_REPAIR);
    assert(strstr(f.text, "trial pending") && strstr(f.text, "Both boot slots") && strstr(f.text, "Boot layout: A/B"));
    setup("UR\r");
    expect(&disk, 2, QCOM_MACOS_RECOVERY_PROBE);
    slots.recovery_pending = 1;
    for (int source = 0; source <= 2; ++source) {
        setup("2345678UR\r");
        expect(&slots, source, QCOM_MACOS_RECOVERY_PROBE);
        assert(strstr(f.text, "Unfinished job"));
    }
    setup("245678UR\r");
    expect(&slots, 3, QCOM_MACOS_RECOVERY_PROBE);
    setup("3\r" ERASE);
    expect(&slots, 3, QCOM_MACOS_RECOVERY_INSTALL);
    setup("2\r");
    expect(&slots, 4, QCOM_MACOS_RECOVERY_CHECK);
    setup("345679\r");
    expect(&disk, QCOM_MACOS_RESET_BLOCKED, QCOM_MACOS_RECOVERY_PROBE);
    setup("23456789UR\r");
    expect(&disk, QCOM_MACOS_MEDIA_INVALID, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "Invalid Recovery files"));
    setup("23456789UR\r");
    expect(&disk, QCOM_MACOS_MEDIA_INCOMPATIBLE, QCOM_MACOS_RECOVERY_PROBE);
    assert(strstr(f.text, "A/B preflight failed"));
    setup("9\r");
    expect(&disk, QCOM_MACOS_RESET_READY, QCOM_MACOS_RECOVERY_PROBE);
    setup("9\r");
    expect(&disk, 3, QCOM_MACOS_RECOVERY_PROBE);
    printf("test_menu: %u cases passed\n", cases);
    return 0;
}
