/* A single input and approval path drives both GOP and the redirected console. */
#include "menu.h"
#include "menu_graphics.h"
#include "../installer/nvme_install.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

enum { SCAN_UP = 0x01, SCAN_DOWN = 0x02 };
enum { KEY_ERROR = -1, KEY_ESC = 27, KEY_UP = 0x10000, KEY_DOWN };

struct console {
    EFI_SYSTEM_TABLE *system;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *in;
    struct menu_graphics graphics;
    const struct qcom_macos_recovery_disk *disk;
    const struct qcom_macos_recovery_choice *request;
    CHAR16 model[41], nsid[11], geometry[48], capacity[48], data[48], range[48], id[65], wire_target[52];
    int local, ufs, drawn, failed;
    CHAR16 *notice;
};

/* The caller runs one menu action, then reports its result after releasing
 * the disk snapshot. Retain only the display identity. */
static int result_ufs;

static CHAR16 *const actions[] = {
    [QCOM_MACOS_RECOVERY_EXIT]        = u"Exit to firmware",
    [QCOM_MACOS_RECOVERY_PROBE]       = u"Re-probe J3 (read-only)",
    [QCOM_MACOS_RECOVERY_CHECK]       = u"Offline check (read-only)",
    [QCOM_MACOS_RECOVERY_INSTALL]     = u"Offline install (erase disk)",
    [QCOM_MACOS_RECOVERY_REPAIR]      = u"Offline repair (EFI only)",
    [QCOM_MACOS_RECOVERY_TCP_INSTALL] = u"Wired install (erase disk)",
    [QCOM_MACOS_RECOVERY_TCP_UPDATE]  = u"Wired update/repair (EFI only)",
    [QCOM_MACOS_RECOVERY_LAB]         = u"RAM volume lab (J3 read-only)",
    [QCOM_MACOS_RECOVERY_FINISH]      = u"Finish installation (keep Data)",
    [QCOM_MACOS_RECOVERY_RESET_DATA]  = u"Reset Data (erase all accounts)",
    [QCOM_MACOS_RECOVERY_UPDATE_SLOT] = u"Update inactive boot slot",
    [QCOM_MACOS_RECOVERY_REVERT_SLOT] = u"Restore previous boot slot"
};
static const char shortcuts[] = "0123456789UR";
_Static_assert(COUNT(shortcuts) == COUNT(actions) + 1, "Recovery shortcuts");

static CHAR16 *action_name(const struct console *ui, UINT32 mode) {
    if (mode == QCOM_MACOS_RECOVERY_PROBE && ui->ufs) return u"Re-probe UFS LUN 0 (read-only)";
    if (mode == QCOM_MACOS_RECOVERY_PROBE && !ui->disk && ui->local < QCOM_MACOS_RESET_ALLOWED)
        return u"Re-probe disks (read-only)";
    if (mode == QCOM_MACOS_RECOVERY_FINISH && ui->local == QCOM_MACOS_RESET_READY) return u"Finish Data reset";
    return actions[mode];
}

static void show(struct console *ui, CHAR16 *text) {
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out = ui->system->ConOut;
    if (!ui->failed && out->OutputString(out, text) != EFI_SUCCESS) ui->failed = 1;
}

static void clear_console(struct console *ui) {
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out = ui->system->ConOut;
    EFI_STATUS (*clear)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *) = out->ClearScreen;
    if (clear && clear(out) != EFI_SUCCESS) ui->failed = 1;
}

static void screen(struct console *ui, CHAR16 *title) {
    clear_console(ui);
    show(ui, u"\r\nQcomMacos Recovery  /  ");
    show(ui, title);
    show(ui, u"\r\n\r\n");
}

static CHAR16 *append(CHAR16 *dest, const CHAR16 *text) {
    while (*text) *dest++ = *text++;
    *dest = 0;
    return dest;
}

static CHAR16 *decimal(CHAR16 *dest, UINT64 value) {
    CHAR16 digits[21];
    CHAR16 *end = digits + 20;
    *end = 0;
    do {
        *--end = '0' + value % 10;
        value /= 10;
    } while (value);
    return append(dest, end);
}

/* At most 11 integral GiB digits and 20 byte digits, 48 units with NUL. */
static void size_line(CHAR16 dest[48], UINT64 bytes) {
    const UINT64 gib = 1ULL << 30;
    UINT64 fraction = bytes % gib * 100 / gib;
    CHAR16 *end = decimal(dest, bytes / gib);
    end = append(end, fraction < 10 ? u".0" : u".");
    end = decimal(end, fraction);
    end = append(end, u" GiB (");
    end = decimal(end, bytes);
    append(end, u" bytes)");
}

static int valid_disk(const struct qcom_macos_recovery_disk *disk) {
    static const UINT8 empty[32] = {0};
    if (!disk) return 0;
    if (disk->ufs) {
        if (disk->ufs != 1 || disk->nsid != 0 || disk->sector != NVME_PLAN_BLOCK ||
            disk->sectors > (1ULL << 32)) return 0;
    } else if (!disk->nsid || disk->nsid == UINT32_MAX ||
               (disk->sector != 512 && disk->sector != NVME_PLAN_BLOCK)) return 0;
    return disk->sectors <= UINT64_MAX / disk->sector &&
           disk->data_blocks && disk->data_blocks <= UINT32_MAX &&
           qcom_macos_full[QCOM_MACOS_DATA].first_4k + disk->data_blocks <= disk->sectors * disk->sector / NVME_PLAN_BLOCK &&
           !boot_log_equal(disk->fingerprint, empty, sizeof(empty));
}

static void describe_disk(struct console *ui, const struct qcom_macos_recovery_disk *disk) {
    ui->disk = disk;
    ui->ufs = disk->ufs;
    UINTN length = 0;
    while (length < COUNT(ui->model) - 1 && disk->model[length]) {
        CHAR16 ch = disk->model[length];
        /* An Identify string must never inject console controls or action numbers. */
        ui->model[length++] = ch >= ' ' && ch <= '~' && ch != '[' && ch != ']' ? ch : '?';
    }
    while (length && ui->model[length - 1] == ' ') --length;
    ui->model[length] = 0;
    if (!length) append(ui->model, u"Model unavailable");
    decimal(ui->nsid, disk->nsid);
    CHAR16 *end = decimal(ui->geometry, disk->sectors);
    end = append(end, u" sectors x ");
    end = decimal(end, disk->sector);
    append(end, u" B");
    size_line(ui->capacity, disk->sectors * disk->sector);
    size_line(ui->data, disk->data_blocks * NVME_PLAN_BLOCK);
    UINT64 scale = NVME_PLAN_BLOCK / disk->sector;
    UINT64 first = qcom_macos_full[QCOM_MACOS_DATA].first_4k * scale;
    end = decimal(ui->range, first);
    end = append(end, u" - ");
    end = decimal(end, first + disk->data_blocks * scale - 1);
    append(end, u" (inclusive)");
    end = append(ui->wire_target, disk->ufs ? u"--storage ufs --disk " : u"--storage nvme --disk ");
    end = decimal(end, disk->sector);
    end = decimal(append(end, u":"), disk->sectors);
    append(end, u":");
    for (unsigned i = 0; i < 32; ++i) {
        ui->id[i * 2] = u"0123456789abcdef"[disk->fingerprint[i] >> 4];
        ui->id[i * 2 + 1] = u"0123456789abcdef"[disk->fingerprint[i] & 15];
    }
    ui->id[64] = 0;
}

static CHAR16 *missing_target(const struct console *ui) {
    if (ui->ufs) return u"No verified UFS LUN 0 target.";
    if (ui->local >= QCOM_MACOS_RESET_ALLOWED && ui->local <= QCOM_MACOS_RESET_BLOCKED)
        return u"No verified J3 NVMe target.";
    return u"No verified J3 NVMe or UFS LUN 0 target.";
}

static void disk_info(struct console *ui, const struct qcom_macos_recovery_disk *disk) {
    if (!disk) {
        show(ui, missing_target(ui));
        show(ui, u"\r\n");
        return;
    }
    show(ui, ui->ufs ? u"UFS LUN 0" : u"J3 NVMe    NSID ");
    if (!ui->ufs) show(ui, ui->nsid);
    show(ui, u"    ");
    show(ui, ui->geometry);
    show(ui, u"\r\nModel      ");
    show(ui, ui->model);
    show(ui, u"\r\nCapacity   ");
    show(ui, ui->capacity);
    show(ui, u"\r\nEst. Data  ");
    show(ui, ui->data);
    show(ui, u"\r\nData LBA   ");
    show(ui, ui->range);
    show(ui, u"\r\nDisk ID    ");
    show(ui, ui->id);
    if (ui->local == 4) show(ui, u"\r\nStatus     Data ready, awaiting publication\r\n");
    else show(ui, disk->installed > 0 ? u"\r\nStatus     QcomMacos installation detected\r\n"
                                      : u"\r\nStatus     No verified QcomMacos installation\r\n");
    if (disk->active_release) {
        CHAR16 release[21];
        decimal(release, disk->active_release);
        show(ui, u"Stable A/B ");
        show(ui, release);
        if (disk->trial_pending) show(ui, u"  (trial pending)");
        if (disk->slot_degraded) show(ui, u"  (one valid state page)");
        show(ui, u"\r\n");
    }
}

static int wait_for_input(struct console *ui) {
    EFI_BOOT_SERVICES *bs = ui->system->BootServices;
    struct menu_graphics *g = &ui->graphics;
    if (g->usb.io) return bs->Stall(16000) == EFI_SUCCESS;
    EFI_EVENT events[3];
    UINTN count = 0, index;
    if (ui->in) events[count++] = ui->in->WaitForKey;
    if (g->mouse) events[count++] = g->mouse->wait;
    if (g->tablet) events[count++] = g->tablet->wait;
    if (!count || !bs) return 0;
    for (UINTN i = 0; i < count; ++i) {
        if (!events[i] || !bs->WaitForEvent)
            return bs->Stall && bs->Stall(10000) == EFI_SUCCESS;
    }
    return bs->WaitForEvent(count, events, &index) == EFI_SUCCESS;
}

static int read_key(struct console *ui) {
    /* A serial CRLF can straddle the disk picker and the action menu. */
    static int after_cr;
    struct menu_graphics *g = &ui->graphics;
    if (!ui->failed && g->pixels) {
        if (present(g)) {
            ui->drawn = 1;
        } else {
            /* Only the initial frame may fall back to the text already on
             * screen. Losing a live confirmation page cancels the request. */
            if (ui->drawn || !ui->in) ui->failed = 1;
            graphics_close(g, ui->system->BootServices);
        }
    }
    while (!ui->failed) {
        EFI_INPUT_KEY key = {0};
        EFI_STATUS status = ui->in ? ui->in->ReadKeyStroke(ui->in, &key) : EFI_NOT_READY;
        if (status == EFI_NOT_READY) {
            int click = poll_pointer(g);
            if (click < 0) break;
            if (click) {
                after_cr = 0;
                return click;
            }
            if (!wait_for_input(ui)) break;
            continue;
        }
        if (status != EFI_SUCCESS) break;
        if (key.ScanCode != SCAN_NULL) {
            after_cr = 0;
            if (key.ScanCode != SCAN_ESC && key.ScanCode != SCAN_UP && key.ScanCode != SCAN_DOWN)
                continue;
            g->positioned = 0;
            if (key.ScanCode == SCAN_ESC) return KEY_ESC;
            return key.ScanCode == SCAN_UP ? KEY_UP : KEY_DOWN;
        }
        if (!key.UnicodeChar) continue;
        /* A serial terminal can send CRLF for one Enter. */
        int skip = after_cr && key.UnicodeChar == '\n';
        after_cr = key.UnicodeChar == '\r';
        if (skip) continue;
        g->positioned = 0;
        return after_cr ? '\n' : key.UnicodeChar;
    }
    ui->failed = 1;
    return KEY_ERROR;
}

static void draw_title(struct menu_graphics *g) {
    begin_frame(g);
    lettering(g, 8, 3, INK, u"QcomMacos Recovery", 2, 18);
}

static void draw_disk(struct console *ui) {
    struct menu_graphics *g = &ui->graphics;
    draw_title(g);
    rectangle(g, 4, 22, g->columns - 8, 53, PANEL);
    if (!ui->disk) {
        label(g, 10, 33, CAUTION, missing_target(ui));
        label(g, 10, 50, INK, u"Check the target and re-probe.");
        return;
    }
    int x = label(g, g->columns - 152, 8, ACCENT, ui->ufs ? u"UFS LUN 0" : u"J3 NVMe  NSID ");
    if (!ui->ufs) label(g, x, 8, ACCENT, ui->nsid);
    const CHAR16 *names[] = {u"Model", u"Capacity", u"Disk", u"Data", u"Data LBA"};
    const CHAR16 *values[] = {ui->model, ui->capacity, ui->geometry, ui->data, ui->range};
    for (unsigned i = 0; i < COUNT(names); ++i) {
        int y = 25 + 10 * i;
        label(g, 9, y, MUTED, names[i]);
        label(g, 64, y, i == 0 ? ACCENT : INK, values[i]);
    }
}

static void draw_controls(struct menu_graphics *g, int editing, int final) {
    button(g, 4, 219, 80, 18, KEY_ESC, KEYCAP);
    label(g, 11, 224, INK, editing ? u"Esc  Cancel" : u"Esc  Exit");
    if (editing) {
        button(g, g->columns / 2 - 50, 219, 80, 18, '\b', KEYCAP);
        label(g, g->columns / 2 - 37, 224, INK, u"Backspace");
    } else {
        label(g, g->columns / 2 - 58, 224, MUTED, u"Up/Down or digit");
    }
    int x = g->columns - 107;
    button(g, x, 219, 103, 18, '\n', final ? CAUTION : ACCENT);
    label(g, x + 10, 224, BACKGROUND, final ? u"Enter  Confirm" : u"Enter  Next >");
}

static int open_console(struct console *ui, EFI_SYSTEM_TABLE *system) {
    if (!system || !system->ConOut || !system->ConOut->OutputString) return 0;
    ui->system = system;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *in = system->ConIn;
    if (in && in->ReadKeyStroke) ui->in = in;
    struct menu_graphics *g = &ui->graphics;
    graphics_open(g, system);
    if (ui->in || g->mouse || g->tablet || g->usb.io) return 1;
    if (ui->disk) show(ui, ui->ufs ? u"UFS LUN 0  /  " : u"J3 NVMe  /  ");
    show(ui, u"QcomMacos Recovery needs a keyboard, serial input or a pointer with GOP.\r\n");
    if (g->pixels) {
        if (ui->disk) draw_disk(ui);
        else draw_title(g);
        label(g, 8, 92, CAUTION, u"No input device detected.");
        label(g, 8, 107, INK, u"Connect a keyboard or mouse and reopen Recovery.");
        present(g);
    }
    graphics_close(g, system->BootServices);
    return 0;
}

static int close_console(struct console *ui) {
    if (ui->drawn && !ui->failed) clear_console(ui);
    graphics_close(&ui->graphics, ui->system->BootServices);
    return !ui->failed;
}

static void disk_option(struct console *ui, const struct qcom_macos_recovery_disk *disk, int selected) {
    describe_disk(ui, disk);
    int number = ui->ufs ? 2 : 1;
    int active = selected == number;
    CHAR16 *title = ui->ufs ? u"[2] UFS LUN 0" : u"[1] J3 NVMe  NSID ";
    show(ui, active ? u"  > " : u"    ");
    show(ui, title);
    if (!ui->ufs) show(ui, ui->nsid);
    show(ui, u"\r\n    ");
    show(ui, ui->model);
    show(ui, u"\r\n    ");
    show(ui, ui->capacity);
    show(ui, u"\r\n    ID  ");
    show(ui, ui->id);
    show(ui, u"\r\n\r\n");

    struct menu_graphics *g = &ui->graphics;
    if (!g->pixels) return;
    int y = ui->ufs ? 117 : 43;
    UINT32 ink = active ? BACKGROUND : INK;
    button(g, 4, y, g->columns - 8, 67, '0' + number, active ? ACCENT : PANEL);
    int x = label(g, 12, y + 7, active ? BACKGROUND : ACCENT, title);
    if (!ui->ufs) label(g, x, y + 7, ink, ui->nsid);
    label(g, 12, y + 21, ink, ui->model);
    label(g, 12, y + 35, ink, ui->capacity);
    label(g, 12, y + 49, ink, u"ID");
    lettering(g, 36, y + 49, ink, ui->id, 1, 12);
}

int qcom_macos_recovery_select_disk(EFI_SYSTEM_TABLE *system, const struct qcom_macos_recovery_disk *nvme,
                             const struct qcom_macos_recovery_disk *ufs) {
    if (!valid_disk(nvme) || nvme->ufs || !valid_disk(ufs) || !ufs->ufs) return 0;
    struct console ui = {0};
    if (!open_console(&ui, system)) return 0;
    struct menu_graphics *g = &ui.graphics;
    int selected = 0;
    for (;;) {
        screen(&ui, u"Choose a target disk");
        if (g->pixels) {
            draw_title(g);
            label(g, 8, 26, INK, u"Choose a target disk");
        }
        disk_option(&ui, nvme, selected);
        disk_option(&ui, ufs, selected);
        show(&ui, u"Up/Down or 1/2 to select  |  Enter to continue  |  Esc or 0 to cancel\r\n");
        if (g->pixels) {
            label(g, 8, 199, MUTED, u"Select a disk, then click Next or press Enter.");
            draw_controls(g, 0, 0);
        }
        int key = read_key(&ui);
        if (key == KEY_ERROR || key == KEY_ESC || key == '0') {
            selected = 0;
            break;
        }
        if (key == '\n' && selected) break;
        if (key == '1' || key == '2') selected = key - '0';
        else if (key == KEY_UP || key == KEY_DOWN)
            selected = selected ? 3 - selected : (key == KEY_UP ? 2 : 1);
        else selected = 0;
    }
    return close_console(&ui) ? selected : 0;
}

static CHAR16 *ufs_source(int local) {
    switch (local) {
    case 1: return u"Offline FAT + wired TCP4 (54572)";
    case 2: return u"EFI rescue + wired TCP4 | No matching Data image";
    case 3: return u"Offline FAT (on-board APFS) + wired TCP4 (54572)";
    case 4: return u"Data ready on UFS LUN 0. Select Finish to publish.";
    case QCOM_MACOS_MEDIA_INVALID: return u"Invalid Recovery files. Check the installer.";
    case QCOM_MACOS_MEDIA_INCOMPATIBLE: return u"Use a single-slot universal install or repair USB.";
    default: return u"Wired TCP4 (54572) | Offline media unavailable";
    }
}

static void draw_actions(struct console *ui, const int *enabled, UINT32 selected) {
    static const struct {
        UINT32 color;
        const CHAR16 *risk, *detail, *effect, *next;
    } info[] = {
        [QCOM_MACOS_RECOVERY_EXIT] = {ACCENT, u"Exit recovery", u"Leave disks untouched.", u"", u"Return to firmware"},
        [QCOM_MACOS_RECOVERY_PROBE] = {ACCENT, u"Read only", u"Scan for available", u"recovery targets.", u"Refresh disk details"},
        [QCOM_MACOS_RECOVERY_CHECK] = {ACCENT, u"Read only", u"Check GPT, EFI,", u"System and Data.", u"Verify installation"},
        [QCOM_MACOS_RECOVERY_INSTALL] = {DANGER, u"Erase all of J3", u"All partitions and", u"files will be lost.", u"Review and confirm"},
        [QCOM_MACOS_RECOVERY_REPAIR] = {CAUTION, u"Rewrite EFI", u"Keep GPT, System", u"and Data.", u"Review and confirm"},
        [QCOM_MACOS_RECOVERY_TCP_INSTALL] = {DANGER, u"Erase all of J3", u"All partitions and", u"files will be lost.", u"Enter IPs and plan"},
        [QCOM_MACOS_RECOVERY_TCP_UPDATE] = {CAUTION, u"Rewrite EFI", u"Keep GPT, System", u"and Data.", u"Enter IPs and plan"},
        [QCOM_MACOS_RECOVERY_LAB] = {ACCENT, u"J3 read only", u"Create a test APFS", u"volume in RAM.", u"Review and confirm"},
        [QCOM_MACOS_RECOVERY_FINISH] = {CAUTION, u"Keep System and Data", u"Rewrite EFI, publish", u"both GPTs and log.", u"Review and confirm"},
        [QCOM_MACOS_RECOVERY_RESET_DATA] = {DANGER, u"Erase Data", u"All accounts and", u"files will be lost.", u"Review and confirm"},
        [QCOM_MACOS_RECOVERY_UPDATE_SLOT] = {ACCENT, u"Trial update", u"Keep the active slot", u"and all user data.", u"Review and confirm"},
        [QCOM_MACOS_RECOVERY_REVERT_SLOT] = {CAUTION, u"Switch versions", u"Restore the retained", u"boot components.", u"Review and confirm"}
    };
    static const CHAR16 *const sources[] = {
        u"Wired TCP4 (54572) | Offline files missing",
        u"Offline FAT + wired TCP4 (54572)",
        u"EFI rescue + wired TCP4 | No matching Data image",
        u"Offline FAT (on-board APFS) + wired TCP4 (54572)",
        u"Data ready on this J3. Select Finish to publish.",
        u"Installed System | Reset Data only",
        u"New Data ready. Select Finish to verify.",
        u"Interrupted reset. Select Reset to start over.",
        u"Reset unavailable. Check the disk and release.",
        u"Invalid Recovery files. Check the installer.",
        u"Board identity unavailable. Use single-slot media."
    };
    struct menu_graphics *g = &ui->graphics;
    draw_disk(ui);
    if (ui->disk) {
        const CHAR16 *state = ui->disk->installed > 0 ? u"QcomMacos installation detected" : u"No verified QcomMacos installation";
        int incompatible = ui->ufs && ui->local == QCOM_MACOS_MEDIA_INCOMPATIBLE;
        if (incompatible) label(g, 8, 77, CAUTION, u"Legacy J3 or dual-slot USB rejected");
        else label(g, 8, 77, INK, ui->local == 4 ? u"Matching installation in progress" : state);
        label(g, g->columns - 98, 77, MUTED, u"ID");
        lettering(g, g->columns - 80, 77, MUTED, ui->id, 1, 12);
        if (ui->disk->recovery_pending && ui->local != 4)
            label(g, 8, 87, CAUTION, enabled[QCOM_MACOS_RECOVERY_TCP_INSTALL]
                  ? u"Unfinished job. V2 install starts over." : u"Unfinished job. Reopen the original recovery tool.");
        else if (qcom_macos_recovery_slot_target(ui->disk))
            label(g, 8, 87, CAUTION, u"A/B target. Use offline boot slot management.");
        else
            label(g, 8, 87, incompatible || ui->local == 4 ? CAUTION : MUTED,
                  ui->ufs && (ui->local < QCOM_MACOS_RESET_ALLOWED || ui->local > QCOM_MACOS_RESET_BLOCKED) ? ufs_source(ui->local) :
                  sources[(unsigned)ui->local < COUNT(sources) ? ui->local : 0]);
    }
    int rows = 0;
    for (unsigned i = 0; i < COUNT(actions); ++i) rows += enabled[i];
    int step = smaller(23, 104 / rows);
    int split = g->columns / 2, y = 97;
    for (UINT32 i = 1; i <= COUNT(actions); ++i) {
        UINT32 mode = i % COUNT(actions);
        if (!enabled[mode]) continue;
        int active = mode == selected;
        button(g, 4, y, split - 7, step - 1, shortcuts[mode], active ? ACCENT : PANEL);
        int baseline = y + (step - 8) / 2;
        CHAR16 digit[] = {shortcuts[mode], 0};
        label(g, 10, baseline, active ? BACKGROUND : info[mode].color, digit);
        const CHAR16 *name = action_name(ui, mode);
        int length = 0;
        while (name[length] && name[length] != '(') ++length;
        lettering(g, 23, baseline, active ? BACKGROUND : INK, name, 1, length);
        y += step;
    }
    rectangle(g, split + 3, 97, split - 7, 103, PANEL);
    int left = split + 10;
    int erase = selected == QCOM_MACOS_RECOVERY_INSTALL || selected == QCOM_MACOS_RECOVERY_TCP_INSTALL;
    label(g, left, 105, info[selected].color, ui->ufs && erase ? u"Erase UFS LUN 0" : info[selected].risk);
    int reset_ready = ui->local == QCOM_MACOS_RESET_READY && selected == QCOM_MACOS_RECOVERY_FINISH;
    int reset_check = ui->local >= QCOM_MACOS_RESET_ALLOWED && selected == QCOM_MACOS_RECOVERY_CHECK;
    label(g, left, 121, INK, reset_ready ? u"Verify the new" : reset_check ? u"Verify GPT, System" : info[selected].detail);
    label(g, left, 132, INK, reset_ready ? u"APFS volume." : reset_check ? u"and Data." : info[selected].effect);
    rectangle(g, left, 151, split - 21, 1, KEYCAP);
    label(g, left, 162, MUTED, u"NEXT");
    label(g, left, 176, INK, info[selected].next);
    if (ui->notice) {
        int length = 0;
        while (ui->notice[length] && ui->notice[length] != '.') ++length;
        lettering(g, 8, 206, CAUTION, ui->notice, 1, length + 1);
    } else if (g->mouse || g->tablet || g->usb.io) {
        label(g, 8, 206, MUTED, u"Click an action, then click Next.");
    }
    draw_controls(g, 0, 0);
}

static UINT32 select_action(struct console *ui, const struct qcom_macos_recovery_disk *disk, int local) {
    int j3 = disk && !disk->ufs;
    int installed = disk && disk->installed > 0;
    int offline = local >= 1 && local <= 4;
    int internal = local >= QCOM_MACOS_RESET_ALLOWED && local <= QCOM_MACOS_RESET_BLOCKED;
    int pending = local == 4 || local == QCOM_MACOS_RESET_READY;
    int interrupted = disk && disk->recovery_pending && !pending;
    int maintenance = installed && !pending && !interrupted;
    int wired = disk && !internal && !pending && !qcom_macos_recovery_slot_target(disk);
    const int enabled[COUNT(actions)] = {
        [QCOM_MACOS_RECOVERY_EXIT] = 1,
        [QCOM_MACOS_RECOVERY_PROBE] = 1,
        [QCOM_MACOS_RECOVERY_CHECK] = disk && !interrupted && (offline || local == QCOM_MACOS_RESET_ALLOWED || local == QCOM_MACOS_RESET_READY),
        [QCOM_MACOS_RECOVERY_INSTALL] = disk && (local == 3 || (local == 1 && !interrupted)),
        [QCOM_MACOS_RECOVERY_REPAIR] = maintenance && offline,
        [QCOM_MACOS_RECOVERY_TCP_INSTALL] = wired,
        [QCOM_MACOS_RECOVERY_TCP_UPDATE] = wired && maintenance,
        [QCOM_MACOS_RECOVERY_LAB] = j3 && maintenance && local == 3,
        [QCOM_MACOS_RECOVERY_FINISH] = disk && pending,
        [QCOM_MACOS_RECOVERY_RESET_DATA] = disk && ((installed && local == QCOM_MACOS_RESET_ALLOWED) || local == QCOM_MACOS_RESET_RETRY),
        [QCOM_MACOS_RECOVERY_UPDATE_SLOT] = j3 && offline && maintenance && disk->update_release,
        [QCOM_MACOS_RECOVERY_REVERT_SLOT] = j3 && offline && maintenance && disk->previous_release
    };
    UINT32 selected = QCOM_MACOS_RECOVERY_PROBE;
    for (;;) {
        screen(ui, u"Choose an action");
        disk_info(ui, disk);
        if (!disk) {
            show(ui, u"Check the target and re-probe.\r\n\r\n");
        } else if (ui->ufs && local == QCOM_MACOS_MEDIA_INCOMPATIBLE) {
            show(ui, u"UFS LUN 0 cannot use legacy J3 or dual-slot (A/B) media.\r\n");
            show(ui, ufs_source(local));
            show(ui, u"\r\n\r\n");
        } else if (qcom_macos_recovery_slot_target(disk) && !pending && !interrupted && !internal) {
            show(ui, u"A/B target. Use offline boot slot management.\r\n\r\n");
        } else if (ui->ufs && !interrupted && !internal) {
            show(ui, u"Source     ");
            show(ui, ufs_source(local));
            if (pending) show(ui, u"\r\n           Finish publishes EFI, both GPTs and the log.");
            show(ui, u"\r\n\r\n");
        } else if (local == QCOM_MACOS_MEDIA_INCOMPATIBLE) {
            show(ui, u"A/B preflight failed. Check device identity or use single-slot media.\r\n\r\n");
        } else if (local == QCOM_MACOS_MEDIA_INVALID) {
            show(ui, u"Invalid Recovery files. Verify the installation media.\r\n\r\n");
        } else if (internal) {
            show(ui, u"Source     Installed System | Data maintenance only\r\n");
            if (local == QCOM_MACOS_RESET_READY) show(ui, u"Data ready. Choose Finish to verify and close the reset.\r\n");
            if (local == QCOM_MACOS_RESET_RETRY) show(ui, u"Interrupted reset. Confirm Reset to start a new APFS format.\r\n");
            if (local == QCOM_MACOS_RESET_BLOCKED) show(ui, u"Reset unavailable. Check the target and release.\r\n");
            show(ui, u"\r\n");
        } else if (pending) {
            if (disk) show(ui, u"Source     Offline FAT | Data ready on this J3 for this release.\r\n"
                                u"           Choose Finish to publish EFI, both GPTs and the log.\r\n\r\n");
        } else if (interrupted) {
            show(ui, u"Unfinished job. Reopen the original recovery tool.\r\n");
            if (wired) show(ui, u"Wired install starts over with a new V2 plan.\r\n");
            if (local == 3) show(ui, ui->ufs ? u"A new offline installation erases UFS LUN 0.\r\n"
                                             : u"A new offline installation erases the entire J3 drive.\r\n");
        } else if (local == 3) {
            show(ui, u"Source     Offline FAT (on-board APFS) + wired TCP4 (54572)\r\n\r\n");
        } else if (local == 2) {
            show(ui, u"Source     Offline FAT (EFI rescue) + wired TCP4 (54572)\r\n"
                     u"           No matching Data image on this media.\r\n\r\n");
        } else {
            show(ui, offline ? u"Source     Offline FAT + wired TCP4 (54572)\r\n\r\n"
                             : u"Source     Wired TCP4 (54572) | Offline files missing\r\n\r\n");
        }
        for (UINT32 i = 1; i <= COUNT(actions); ++i) {
            UINT32 mode = i % COUNT(actions);  /* Exit last. */
            if (!enabled[mode]) continue;
            show(ui, mode == selected ? u"  > [" : u"    [");
            CHAR16 key[] = {shortcuts[mode], 0};
            show(ui, key);
            show(ui, u"] ");
            show(ui, action_name(ui, mode));
            show(ui, u"\r\n");
        }
        show(ui, u"\r\n");
        if (ui->notice) show(ui, ui->notice);
        show(ui, u"Up/Down or number to select  |  Enter to continue  |  Esc to exit\r\n");
        if (ui->graphics.pixels) draw_actions(ui, enabled, selected);
        ui->notice = NULL;
        int key = read_key(ui);
        if (key == KEY_ERROR || key == KEY_ESC) return QCOM_MACOS_RECOVERY_EXIT;
        if (key == '\n') return selected;
        if (key == KEY_UP || key == KEY_DOWN) {
            UINT32 step = key == KEY_UP ? COUNT(actions) - 1 : 1;
            do {
                selected = (selected + step) % COUNT(actions);
            } while (!enabled[selected]);
        } else {
            if (key >= 'a' && key <= 'z') key -= 'a' - 'A';
            selected = QCOM_MACOS_RECOVERY_PROBE;
            ui->notice = u"Choose one of the listed actions.\r\n";
            for (UINT32 i = 0; i < COUNT(actions); ++i) {
                if (key == shortcuts[i] && enabled[i]) {
                    selected = i;
                    ui->notice = NULL;
                    break;
                }
            }
        }
    }
}

/* Mouse-only systems enter individual characters through the same line
 * editor as serial and keyboard users. No control supplies a whole answer. */
static void draw_keyboard(struct menu_graphics *g) {
    static const CHAR16 *const rows[] = {u"1234567890.", u"QWERTYUIOP", u"ASDFGHJKL", u"ZXCVBNM"};
    int width = (g->columns - 8) / 11;
    for (unsigned row = 0; row < COUNT(rows); ++row) {
        int count = 0;
        while (rows[row][count]) ++count;
        int left = (g->columns - count * width) / 2;
        int y = 157 + 15 * row;
        for (int col = 0; col < count; ++col) {
            int x = left + col * width;
            button(g, x, y, width - 2, 13, rows[row][col], KEYCAP);
            lettering(g, x + (width - 7) / 2, y + 3, INK, rows[row] + col, 1, 1);
        }
    }
}

static void draw_input(struct console *ui, const CHAR16 *prompt, const CHAR16 *text,
                       UINTN length, int invalid, int final) {
    struct menu_graphics *g = &ui->graphics;
    const struct qcom_macos_recovery_choice *request = ui->request;
    UINT32 mode = request->mode;
    draw_disk(ui);
    label(g, 8, 77, INK, action_name(ui, mode));
    if (mode == QCOM_MACOS_RECOVERY_INSTALL || mode == QCOM_MACOS_RECOVERY_TCP_INSTALL) {
        label(g, 8, 87, DANGER, ui->ufs ? u"All partitions and files on UFS LUN 0 will be lost."
                                        : u"All J3 partitions and files will be lost forever.");
        if (ui->local == 3 && mode == QCOM_MACOS_RECOVERY_INSTALL) {
            label(g, 8, 99, INK, u"Keep USB attached for on-board APFS creation.");
            label(g, 8, 109, INK, ui->ufs ? u"After restart, select UFS LUN 0 and Finish."
                                          : u"After restart, select J3 and Finish.");
        }
    } else if (mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT || mode == QCOM_MACOS_RECOVERY_REVERT_SLOT) {
        CHAR16 version[21];
        int update = mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT;
        label(g, 8, 87, ACCENT, update ? u"Trial the new slot. Keep the active version." :
                                         u"Activate the retained version.");
        decimal(version, update ? ui->disk->update_release : ui->disk->previous_release);
        label(g, 8, 100, MUTED, u"Boot version");
        label(g, 92, 100, INK, version);
    } else if (mode == QCOM_MACOS_RECOVERY_RESET_DATA) {
        label(g, 8, 87, DANGER, u"All accounts and user files will be erased.");
        label(g, 8, 99, INK, u"Keep EFI, System and both partition tables.");
    } else if (mode == QCOM_MACOS_RECOVERY_LAB) {
        label(g, 8, 87, ACCENT, u"Create APFS in RAM. J3 stays read-only.");
    } else if (mode == QCOM_MACOS_RECOVERY_FINISH && ui->local == QCOM_MACOS_RESET_READY) {
        label(g, 8, 87, CAUTION, u"Verify the new Data volume and close the reset.");
    } else if (mode == QCOM_MACOS_RECOVERY_FINISH) {
        label(g, 8, 87, CAUTION, u"Rewrite EFI and publish both GPTs and the log.");
        label(g, 8, 99, INK, u"Keep System and the completed Data volume.");
    } else {
        label(g, 8, 87, CAUTION, qcom_macos_recovery_slot_target(ui->disk) ? u"Replace both boot slots and their history."
                                                                   : u"Rewrite EFI only. Keep GPT, System and Data.");
        if (mode == QCOM_MACOS_RECOVERY_REPAIR)
            label(g, 8, 99, INK, ui->disk->slot_media ? u"Install a new A/B boot area." : u"Install single-slot boot files.");
    }
    if (mode == QCOM_MACOS_RECOVERY_TCP_INSTALL || mode == QCOM_MACOS_RECOVERY_TCP_UPDATE) {
        if (request->digest[0] && text != request->digest) {
            int x = label(g, 8, 97, MUTED, u"TCP4  ");
            x = label(g, x, 97, INK, request->peer_ip);
            x = label(g, x, 97, MUTED, u" -> ");
            label(g, x, 97, INK, request->local_ip);
            label(g, 8, 107, MUTED, u"SHA-256");
            lettering(g, 62, 107, INK, request->digest, 1, 32);
            label(g, 62, 116, INK, request->digest + 32);
        } else {
            label(g, 8, 97, MUTED, ui->wire_target);
            lettering(g, 8, 107, INK, ui->id, 1, 32);
            label(g, 8, 116, INK, ui->id + 32);
        }
    }
    label(g, 8, 126, invalid ? DANGER : INK, invalid ? u"Invalid entry. Cancel to start again." : prompt);
    rectangle(g, 4, 136, g->columns - 8, 19, PANEL);
    int x = lettering(g, 8, 137, ACCENT, text, 1, 32);
    if (length > 32) x = label(g, 8, 146, ACCENT, text + 32);
    rectangle(g, x + 1, length > 32 ? 146 : 137, 1, 8, ACCENT);
    if (g->mouse || g->tablet || g->usb.io) draw_keyboard(g);
    else label(g, 8, 171, MUTED, u"Type your answer, then press Enter. Esc cancels.");
    draw_controls(g, 1, final);
}

static int read_line(struct console *ui, CHAR16 *prompt, CHAR16 *text, UINTN capacity, int final) {
    show(ui, prompt);
    UINTN length = 0;
    int invalid = 0;
    for (;;) {
        text[length] = 0;
        if (ui->graphics.pixels) draw_input(ui, prompt, text, length, invalid, final);
        int key = read_key(ui);
        if (key == KEY_ERROR) return 0;
        if (key == KEY_ESC) {
            ui->notice = u"Cancelled. No changes made.\r\n";
            return 0;
        }
        if (key == '\n') {
            show(ui, u"\r\n");
            return !ui->failed && !invalid;
        }
        if (key == '\b' || key == 127) {
            if (length) {
                --length;
                show(ui, u"\b \b");
            }
        } else if (key < ' ' || key > '~' || length + 1 >= capacity) {
            /* Consume the rest of the line. Never accept a truncated approval. */
            invalid = 1;
        } else {
            CHAR16 echo[] = {(CHAR16)key, 0};
            text[length++] = echo[0];
            show(ui, echo);
        }
    }
}

static int wired_source(struct console *ui, struct qcom_macos_recovery_choice *request) {
    EFI_IPv4_ADDRESS local, peer;
    UINT8 digest[32];
    screen(ui, actions[request->mode]);
    show(ui, ui->ufs ? u"UFS LUN 0  /  TCP4 54572\r\n" : u"J3 NVMe  /  TCP4 54572\r\n");
    show(ui, ui->wire_target);
    show(ui, ui->id);
    show(ui, u"\r\nUse the configured board address and the host's plan. Esc cancels.\r\n\r\n");
    ui->notice = u"Invalid board IPv4 address. No changes made.\r\n";
    if (!read_line(ui, u"1/3  Board IPv4 > ", request->local_ip, COUNT(request->local_ip), 0) ||
        !nvme_address(request->local_ip, &local)) return 0;
    ui->notice = u"Enter a valid, different host IPv4 address. No changes made.\r\n";
    if (!read_line(ui, u"2/3  Host IPv4 > ", request->peer_ip, COUNT(request->peer_ip), 0) ||
        !nvme_address(request->peer_ip, &peer) || boot_log_equal(&local, &peer, sizeof(peer))) return 0;
    ui->notice = u"Expected a 64-digit hexadecimal plan SHA-256. No changes made.\r\n";
    return read_line(ui, u"3/3  Plan SHA-256 (64 hex digits)\r\n> ", request->digest,
                     COUNT(request->digest), 0) && nvme_parse_hash(request->digest, digest);
}

static int confirm(struct console *ui, CHAR16 *prompt, const CHAR16 *expected, int final) {
    CHAR16 reply[7];
    ui->notice = u"Not confirmed. No changes made.\r\n";
    if (!read_line(ui, prompt, reply, COUNT(reply), final)) return 0;
    for (UINTN i = 0; ; ++i) {
        CHAR16 ch = reply[i];
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
        if (ch != expected[i]) return 0;
        if (!ch) return 1;
    }
}

static int confirm_write(struct console *ui, const struct qcom_macos_recovery_disk *disk,
                         struct qcom_macos_recovery_choice *request) {
    int erase = request->mode == QCOM_MACOS_RECOVERY_INSTALL || request->mode == QCOM_MACOS_RECOVERY_TCP_INSTALL;
    screen(ui, action_name(ui, request->mode));
    disk_info(ui, disk);
    if (request->digest[0]) {
        show(ui, u"TCP4       ");
        show(ui, request->peer_ip);
        show(ui, u" -> ");
        show(ui, request->local_ip);
        show(ui, u"\r\nPlan       ");
        show(ui, request->digest);
        show(ui, u"\r\n");
    } else {
        show(ui, ui->local >= QCOM_MACOS_RESET_ALLOWED ? u"Source     Installed System\r\n" : u"Source     Offline FAT\r\n");
    }
    show(ui, u"\r\nEsc cancels at any step. Press Enter after each answer.\r\n");
    if (ui->local == 3 && request->mode == QCOM_MACOS_RECOVERY_INSTALL) {
        show(ui, u"Keep USB attached for on-board APFS. After restart, select ");
        show(ui, ui->ufs ? u"UFS LUN 0 and Finish.\r\n" : u"J3 and Finish.\r\n");
    }
    if (request->mode == QCOM_MACOS_RECOVERY_TCP_INSTALL) {
        if (disk->recovery_pending) show(ui, u"Starting over discards the unfinished job.\r\n");
        show(ui, u"V2 install creates Data automatically when you boot the selected disk.\r\n");
    }
    if (request->mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT || request->mode == QCOM_MACOS_RECOVERY_REVERT_SLOT) {
        int update = request->mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT;
        CHAR16 version[21];
        show(ui, update ? u"Write the inactive boot slot. Retain the current version.\r\n" :
                          u"Select the retained boot components. Keep all user files.\r\n");
        show(ui, u"Boot version ");
        decimal(version, disk->active_release);
        show(ui, version);
        show(ui, u" -> ");
        decimal(version, update ? disk->update_release : disk->previous_release);
        show(ui, version);
        show(ui, u"\r\n\r\n");
    } else if (request->mode == QCOM_MACOS_RECOVERY_RESET_DATA) {
        show(ui, ui->ufs ? u"WARNING  Erase all UFS Data accounts and files. This cannot be undone.\r\n"
                         : u"WARNING  Erase all J3 Data accounts and files. This cannot be undone.\r\n");
        show(ui, u"Keep EFI, System and both GPTs. Reopen this program after restart.\r\n\r\n");
    } else if (request->mode == QCOM_MACOS_RECOVERY_FINISH && ui->local == QCOM_MACOS_RESET_READY) {
        show(ui, u"Verify the new Data volume and clear only the reset record.\r\n\r\n");
    } else if (request->mode == QCOM_MACOS_RECOVERY_LAB) {
        show(ui, u"Create a test APFS volume in RAM. J3 stays read-only.\r\n\r\n");
    } else if (request->mode == QCOM_MACOS_RECOVERY_FINISH) {
        show(ui, u"Data is ready. Rewrite EFI and publish both GPTs and the log.\r\n"
                 u"System and Data will be preserved.\r\n\r\n");
    } else if (erase) {
        show(ui, ui->ufs ? u"WARNING  Erasing UFS LUN 0 destroys all partitions, accounts and files.\r\n"
                         : u"WARNING  Erasing J3 destroys all partitions, accounts and files.\r\n");
        show(ui, u"GPT, EFI, System and Data will be replaced. This cannot be undone.\r\n\r\n");
    } else {
        show(ui, u"Only EFI will be rewritten. GPT, System and Data will be preserved.\r\n\r\n");
        if (qcom_macos_recovery_slot_target(disk))
            show(ui, u"Both boot slots and all previous versions will be replaced.\r\n");
    }
    if (request->mode == QCOM_MACOS_RECOVERY_REPAIR || request->mode == QCOM_MACOS_RECOVERY_INSTALL)
        show(ui, disk->slot_media ? u"Boot layout: A/B\r\n" : u"Boot layout: single slot\r\n");
    if (!confirm(ui, ui->ufs ? u"1  Select UFS LUN 0. Type UFS0 > " : u"1  Select target disk. Type J3 > ",
                 ui->ufs ? u"UFS0" : u"J3", 0)) return 0;
    if (request->mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT)
        return confirm(ui, u"2  Stage boot update. Type UPDATE > ", u"UPDATE", 1);
    if (request->mode == QCOM_MACOS_RECOVERY_REVERT_SLOT)
        return confirm(ui, u"2  Switch boot version. Type REVERT > ", u"REVERT", 1);
    if (request->mode == QCOM_MACOS_RECOVERY_RESET_DATA) {
        if (!confirm(ui, u"2  Erase all accounts. Type RESET > ", u"RESET", 0)) return 0;
        return confirm(ui, u"3  Erase Data now? [y/N] > ", u"Y", 1);
    }
    if (request->mode == QCOM_MACOS_RECOVERY_LAB)
        return confirm(ui, u"2  Run the RAM volume lab. Type LAB > ", u"LAB", 1);
    if (request->mode == QCOM_MACOS_RECOVERY_FINISH && ui->local == QCOM_MACOS_RESET_READY)
        return confirm(ui, u"2  Finish Data reset. Type FINISH > ", u"FINISH", 1);
    if (request->mode == QCOM_MACOS_RECOVERY_FINISH)
        return confirm(ui, u"2  Publish the installation. Type FINISH > ", u"FINISH", 1);
    if (!erase) return confirm(ui, u"2  Confirm EFI only. Type EFI > ", u"EFI", 1);
    if (!confirm(ui, u"2  Confirm loss of all data. Type ERASE > ", u"ERASE", 0)) return 0;
    return confirm(ui, ui->ufs ? u"3  Erase UFS LUN 0 and install now? [y/N] > "
                               : u"3  Erase J3 and install now? [y/N] > ", u"Y", 1);
}

int qcom_macos_recovery_menu(EFI_SYSTEM_TABLE *system, const struct qcom_macos_recovery_disk *target,
                      int local, struct qcom_macos_recovery_choice *choice) {
    result_ufs = 0;
    if (!choice) return 0;
    *choice = (struct qcom_macos_recovery_choice){0};
    int ufs = target && target->ufs;
    struct console ui = {.local = local, .ufs = ufs};
    if (!valid_disk(target)) target = NULL;
    if (target) describe_disk(&ui, target);
    if (!open_console(&ui, system)) return 0;
    struct qcom_macos_recovery_choice request;
    ui.request = &request;
    while (!ui.failed) {
        UINT32 mode = select_action(&ui, target, local);
        if (ui.failed) break;
        request = (struct qcom_macos_recovery_choice){.mode = mode};
        if (mode == QCOM_MACOS_RECOVERY_TCP_INSTALL || mode == QCOM_MACOS_RECOVERY_TCP_UPDATE) {
            if (!wired_source(&ui, &request)) continue;
        }
        if (mode == QCOM_MACOS_RECOVERY_INSTALL || mode == QCOM_MACOS_RECOVERY_REPAIR ||
            mode == QCOM_MACOS_RECOVERY_TCP_INSTALL || mode == QCOM_MACOS_RECOVERY_TCP_UPDATE ||
            mode == QCOM_MACOS_RECOVERY_LAB || mode == QCOM_MACOS_RECOVERY_FINISH || mode == QCOM_MACOS_RECOVERY_RESET_DATA ||
            mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT || mode == QCOM_MACOS_RECOVERY_REVERT_SLOT) {
            if (!confirm_write(&ui, target, &request)) continue;
        }
        if (!close_console(&ui)) return 0;
        result_ufs = ui.ufs && mode > QCOM_MACOS_RECOVERY_PROBE;
        *choice = request;
        return 1;
    }
    close_console(&ui);
    return 0;
}

static CHAR16 *result_step(UINT32 mode, int local, EFI_STATUS status, int ufs) {
    if (status) {
        if (status == BOOT_LOG_MEDIA_CHANGED || status == BOOT_LOG_NO_MEDIA)
            return ufs ? u"Check the device and re-probe UFS LUN 0."
                       : u"Check the drive connection and re-probe J3.";
        if (mode == QCOM_MACOS_RECOVERY_TCP_INSTALL || mode == QCOM_MACOS_RECOVERY_TCP_UPDATE)
            return u"Re-probe and approve a fresh plan on the host.";
        if (local == QCOM_MACOS_RESET_READY)
            return u"Reopen Reset Data. Run Check before Finish.";
        if (local == QCOM_MACOS_RESET_ALLOWED || local == QCOM_MACOS_RESET_RETRY)
            return ufs ? u"Reopen Reset Data from UFS LUN 0 and re-probe."
                       : u"Reopen Reset Data from J3 and re-probe.";
        if (local == 4)
            return u"Use the same USB. Run Check before Finish.";
        if (mode == QCOM_MACOS_RECOVERY_REPAIR || mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT ||
            mode == QCOM_MACOS_RECOVERY_REVERT_SLOT)
            return u"Run Offline check with matching USB media.";
        return ufs ? u"Check the recovery USB and re-probe UFS LUN 0."
                   : u"Check the recovery USB and re-probe J3.";
    }
    if (mode == QCOM_MACOS_RECOVERY_RESET_DATA || (mode == QCOM_MACOS_RECOVERY_CHECK && local == QCOM_MACOS_RESET_READY))
        return u"Reopen Reset Data and select Finish.";
    if ((mode == QCOM_MACOS_RECOVERY_INSTALL && local == 3) || (mode == QCOM_MACOS_RECOVERY_CHECK && local == 4))
        return ufs ? u"Keep USB attached. Select UFS LUN 0, then Finish."
                   : u"Keep USB attached. Select J3, then Finish.";
    if (mode == QCOM_MACOS_RECOVERY_FINISH && local == QCOM_MACOS_RESET_READY)
        return ufs ? u"Boot from UFS LUN 0 to use the new Data volume." : u"Boot from J3 to use the new Data volume.";
    if (mode == QCOM_MACOS_RECOVERY_CHECK && local == QCOM_MACOS_RESET_ALLOWED)
        return ufs ? u"Check passed. Boot from UFS LUN 0." : u"Check passed. Boot from J3.";
    if (mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT)
        return u"Remove USB. Boot from J3 to try the new slot.";
    if (mode == QCOM_MACOS_RECOVERY_REVERT_SLOT)
        return u"Remove USB. Boot the previous slot from J3.";
    return ufs ? u"Remove the recovery drive and boot from UFS LUN 0."
               : u"Remove the recovery drive and boot from J3.";
}

void qcom_macos_recovery_result(EFI_SYSTEM_TABLE *system, UINT32 mode, int local, EFI_STATUS status) {
    int ufs = result_ufs;
    result_ufs = 0;
    if (mode <= QCOM_MACOS_RECOVERY_PROBE || mode >= COUNT(actions)) return;
    if (!system || !system->ConOut || !system->ConOut->OutputString) return;
    struct console ui = {.system = system, .in = system->ConIn, .local = local, .ufs = ufs};
    CHAR16 *target = ufs ? u"UFS LUN 0" : u"J3 NVMe";
    CHAR16 *name = action_name(&ui, mode);
    CHAR16 *outcome = status ? u"Failed" : u"Complete";
    CHAR16 *next = result_step(mode, local, status, ufs);
    CHAR16 code[32];
    show(&ui, u"\r\n");
    show(&ui, target);
    show(&ui, u"  /  ");
    show(&ui, name);
    show(&ui, u"  /  ");
    show(&ui, outcome);
    if (status) {
        decimal(append(code, u"EFI status "), status);
        show(&ui, u"\r\n");
        show(&ui, code);
    }
    show(&ui, u"\r\n");
    show(&ui, next);
    show(&ui, u"\r\nReturning to firmware in 4s. Enter or Esc to exit now.\r\n");

    struct menu_graphics *g = &ui.graphics;
    graphics_open(g, system);
    if (g->pixels) {
        draw_title(g);
        label(g, g->columns - 152, 8, ACCENT, target);
        label(g, 8, 37, INK, name);
        rectangle(g, 4, 53, g->columns - 8, 114, PANEL);
        lettering(g, 12, 66, status ? DANGER : ACCENT, outcome, 2, 8);
        if (status) label(g, 12, 93, INK, code);
        label(g, 12, 122, MUTED, u"NEXT");
        label(g, 12, 138, INK, next);
        button(g, 4, 219, 80, 18, KEY_ESC, ACCENT);
        label(g, 11, 224, BACKGROUND, u"Exit now");
        label(g, 94, 224, MUTED, u"Enter or Esc  |  Auto exit in 4s");
        ui.drawn = present(g);
    }

    /* WaitForEvent can block forever. Ignore the LF left by a serial CRLF. */
    EFI_BOOT_SERVICES *bs = system->BootServices;
    for (unsigned tick = 0; bs && bs->Stall && tick < 80; ++tick) {
        EFI_INPUT_KEY key = {0};
        if (ui.in && ui.in->ReadKeyStroke && ui.in->ReadKeyStroke(ui.in, &key) == EFI_SUCCESS &&
            (key.ScanCode == SCAN_ESC || key.UnicodeChar == KEY_ESC || key.UnicodeChar == '\r')) break;
        if (ui.drawn && poll_pointer(g) == KEY_ESC) break;
        if (bs->Stall(50000) != EFI_SUCCESS) break;
    }
    graphics_close(g, bs);
}
