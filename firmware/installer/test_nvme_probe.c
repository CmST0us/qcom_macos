/* Host-only boot services and NVMe admin queue. All identities are synthetic. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nvme_install.h"

#pragma pack(push, 1)
struct test_path {
    EFI_DEVICE_PATH_PROTOCOL vendor;
    UINT8 vendor_guid[16];
    EFI_DEVICE_PATH_PROTOCOL root;
    UINT32 hid, uid;
    UINT8 hops[3][6];
    EFI_DEVICE_PATH_PROTOCOL pci;
    UINT8 function, device;
    EFI_DEVICE_PATH_PROTOCOL ns;
    UINT32 nsid;
    UINT64 eui;
    EFI_DEVICE_PATH_PROTOCOL end;
};
#pragma pack(pop)

static const EFI_GUID pass_guid = {
    0x52c78312, 0x8edc, 0x4233, {0x98, 0xf2, 0x1a, 0x1a, 0xa5, 0xe3, 0x88, 0xa5}
};
static const EFI_DEVICE_PATH_PROTOCOL end_node = {0x7f, 0xff, {4, 0}};

struct reply {
    EFI_STATUS status;
    UINT32 error;
    int length_delta;
    int no_completion, no_data, replace_buffer, replace_completion;
};

static struct fixture {
    struct test_path whole, target, peer;
    struct boot_log_partition disk;
    UINTN path_offset;
    EFI_HANDLE order[2], *handles;
    EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL pass;
    EFI_NVM_EXPRESS_PASS_THRU_MODE mode;
    EFI_STATUS locate_status, open_status, allocate_status;
    UINT8 *pool, *dma;
    UINTN pool_bytes;
    struct reply replies[2];
    UINT8 sn[20];
    UINT16 temperature;
    unsigned locates, opens, commands;
} f;
static unsigned cases;

static EFI_STATUS locate(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                         UINTN *count, EFI_HANDLE **handles) {
    assert(type == ByProtocol && guid_eq(guid, &pass_guid) && !key);
    assert(!f.handles && !f.locates);
    ++f.locates;
    if (EFI_ERROR(f.locate_status)) return f.locate_status;
    f.handles = malloc(sizeof(f.order));
    assert(f.handles);
    memcpy(f.handles, f.order, sizeof(f.order));
    *handles = f.handles;
    *count = 2;
    return f.locate_status;
}

static EFI_STATUS handle_protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    if (guid_eq(guid, &gEfiDevicePathProtocolGuid)) {
        assert(handle == &f.target || handle == &f.peer || handle == &f.whole);
        *out = (UINT8 *)handle + f.path_offset;
        return EFI_SUCCESS;
    }
    assert(guid_eq(guid, &pass_guid) && handle == &f.target && !f.opens);
    ++f.opens;
    *out = &f.pass;
    return f.open_status;
}

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN bytes, void **out) {
    assert(type == EfiLoaderData && !f.pool && bytes >= 4096);
    if (EFI_ERROR(f.allocate_status)) return f.allocate_status;
    /* Simulate ordinary pool alignment and stale data. */
    UINT8 *allocation = malloc(bytes + 8);
    assert(allocation);
    f.pool = allocation + 8;
    f.pool_bytes = bytes;
    memset(f.pool, 0xa5, bytes);
    *out = f.pool;
    return f.allocate_status;
}

static EFI_STATUS release(void *ptr) {
    assert(ptr);
    if (ptr == f.handles) {
        free(f.handles);
        f.handles = NULL;
    } else {
        assert(ptr == f.pool);
        if (f.dma) {
            for (unsigned i = 4; i < 24; ++i) assert(f.dma[i] == 0);
        }
        free(f.pool - 8);
        f.pool = f.dma = NULL;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS pass_thru(EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL *pass, UINT32 nsid,
                            EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET *packet, EFI_EVENT event) {
    assert(pass == &f.pass && !event && f.commands < 2);
    const unsigned index = f.commands++;
    const struct reply *reply = &f.replies[index];
    const EFI_NVM_EXPRESS_COMMAND *cmd = packet->NvmeCmd;
    assert(cmd && packet->NvmeCompletion && packet->QueueType == 0 && packet->CommandTimeout);
    assert(!packet->MetadataBuffer && !packet->MetadataLength);
    assert(!cmd->Cdw0.FusedOperation && !cmd->Cdw0.Reserved && cmd->Flags == 4);
    assert(!cmd->Cdw2 && !cmd->Cdw3 && !cmd->Cdw11 && !cmd->Cdw12 &&
           !cmd->Cdw13 && !cmd->Cdw14 && !cmd->Cdw15 && cmd->Nsid == nsid);
    UINT8 *data = packet->TransferBuffer;
    assert(f.pool && data >= f.pool && data + packet->TransferLength <= f.pool + f.pool_bytes);
    assert(!f.mode.IoAlign || (uintptr_t)data % f.mode.IoAlign == 0);
    for (unsigned i = 0; i < packet->TransferLength; ++i) assert(data[i] == 0);
    if (index == 0) {
        assert(cmd->Cdw0.Opcode == 6 && nsid == 0 && cmd->Cdw10 == 1);
        assert(packet->TransferLength == 4096);
        f.dma = data;
        if (!reply->no_data) {
            memset(data, 0x77, 4096);
            memcpy(data + 4, f.sn, sizeof(f.sn));
        }
    } else {
        assert(cmd->Cdw0.Opcode == 2 && nsid == UINT32_MAX && cmd->Cdw10 == 0x007f0002);
        assert(packet->TransferLength == 512 && data == f.dma);
        if (!reply->no_data) {
            data[0] = 0x02; /* Critical warning is separate from composite temperature. */
            data[1] = (UINT8)f.temperature;
            data[2] = (UINT8)(f.temperature >> 8);
        }
    }
    /* Even an unsuccessful transfer can have filled the entire DMA buffer. */
    if (!reply->no_completion) packet->NvmeCompletion->DW3 = 0x1abcd | reply->error;
    packet->TransferLength += reply->length_delta;
    if (reply->replace_buffer) packet->TransferBuffer = NULL;
    if (reply->replace_completion) packet->NvmeCompletion = NULL;
    return reply->status;
}

static EFI_BOOT_SERVICES services = {
    .LocateHandleBuffer = locate, .HandleProtocol = handle_protocol,
    .AllocatePool = allocate, .FreePool = release
};

static void setup(void) {
    f = (struct fixture){
        .whole = {
            .vendor = {1, 4, {20, 0}},
            .root = {2, 1, {12, 0}}, .hid = 0x0a0841d0, .uid = 2,
            .hops = {{1, 1, 6, 0, 0, 0}, {1, 1, 6, 0, 0, 0}, {1, 1, 6, 0, 0, 3}},
            .pci = {1, 1, {6, 0}},
            .ns = {3, 0x17, {16, 0}}, .nsid = 7, .eui = 0x8877665544332211ULL,
            .end = end_node
        },
        .order = {&f.peer, &f.target},
        .mode = {.Attributes = 0x0f, .IoAlign = 4096, .NvmeVersion = 0x10100},
        .pass = {.Mode = &f.mode, .PassThru = pass_thru},
        .temperature = 307
    };
    f.target = f.whole;
    f.target.ns = end_node;
    f.peer = f.target;
    ++f.peer.uid;
    memset(f.sn, ' ', sizeof(f.sn));
    f.sn[1] = 'Q';
    f.sn[10] = '8';
    assert(boot_log_device(&services, &f.whole, &f.disk));
    assert(!f.disk.hd && f.disk.parent_bytes == offsetof(struct test_path, end));
    assert(boot_log_j3(f.disk.path, &f.whole.ns));
}

static void expect(EFI_STATUS status, unsigned commands, UINT16 temperature) {
    UINT8 serial[20], empty[20] = {0};
    UINT16 kelvin = 999;
    memset(serial, 0xa5, sizeof(serial));
    assert(nvme_probe_controller(&services, &f.disk, serial, &kelvin) == status);
    assert(f.commands == commands && kelvin == temperature);
    assert(!memcmp(serial, status == EFI_SUCCESS ? f.sn : empty, sizeof(serial)));
    assert(!f.pool && !f.handles && !f.dma);
    ++cases;
}

static void test_controllers(void) {
    setup();
    expect(EFI_SUCCESS, 2, 307);
    setup();
    f.peer = f.target;
    ++f.peer.vendor_guid[0];
    expect(EFI_SUCCESS, 2, 307);
    setup();
    f.peer = f.target;
    ++f.peer.hops[2][5];
    expect(EFI_SUCCESS, 2, 307);
    setup();
    f.path_offset = offsetof(struct test_path, pci); /* PCI/NVMe/End */
    ++f.peer.device;
    assert(boot_log_device(&services, &f.whole, &f.disk));
    expect(EFI_SUCCESS, 2, 307);
    setup();
    f.order[0] = &f.target;
    f.order[1] = &f.peer;
    f.mode.IoAlign = 1;
    f.whole.eui = 0;
    f.sn[19] = 'B';
    expect(EFI_SUCCESS, 2, 307);
    setup();
    f.peer = f.target;
    expect(EFI_UNSUPPORTED, 0, 0);
    assert(!f.opens);
    setup();
    ++f.target.device;
    expect(EFI_NOT_FOUND, 0, 0);
    setup();
    f.target.pci = end_node;
    expect(EFI_NOT_FOUND, 0, 0);
    setup();
    f.target = f.whole;
    expect(EFI_NOT_FOUND, 0, 0);
    setup();
    f.target.ns.SubType = 1; /* End Instance */
    expect(EFI_NOT_FOUND, 0, 0);
}

static void setup_qcom_macos_path(void) {
    setup();
    const UINT8 vendor[] = {0x66, 0x86, 0x07, 0xbb, 0xad, 0xc0, 0x1e, 0x41,
                            0x98, 0x18, 0x3a, 0xc5, 0xe7, 0x68, 0x0b, 0x47};
    memcpy(f.whole.vendor_guid, vendor, sizeof(vendor));
    f.path_offset = offsetof(struct test_path, root);
}

static void test_qcom_macos_controller_prefix(void) {
    setup_qcom_macos_path();
    expect(EFI_SUCCESS, 2, 307);
    setup_qcom_macos_path();
    ++f.whole.vendor_guid[15];
    expect(EFI_NOT_FOUND, 0, 0);
    setup_qcom_macos_path();
    ++f.target.hops[2][5];
    expect(EFI_NOT_FOUND, 0, 0);
    setup_qcom_macos_path();
    ++f.whole.uid;
    ++f.target.uid;
    expect(EFI_NOT_FOUND, 0, 0);
    setup_qcom_macos_path();
    f.peer = f.target;
    expect(EFI_UNSUPPORTED, 0, 0);
}

static void reject_disk(void) {
    expect(EFI_UNSUPPORTED, 0, 0);
    assert(!f.locates);
}

static void test_installer(void) {
    setup();
    UINT32 nsid = 0;
    assert(nvme_j3_namespace(&f.disk, &nsid) && nsid == f.whole.nsid);
    ++f.whole.uid;
    assert(!nvme_j3_namespace(&f.disk, &nsid));
    --f.whole.uid;
    f.whole.hops[2][5] = 4;
    assert(!nvme_j3_namespace(&f.disk, &nsid));
    f.whole.hops[2][5] = 3;
    f.whole.vendor.SubType = 1;
    assert(!nvme_j3_namespace(&f.disk, &nsid));

    EFI_IPv4_ADDRESS address;
    assert(nvme_address(u"192.0.2.3", &address) && address.Addr[3] == 3);
    assert(!nvme_address(u"10.0.000.1", &address));
    assert(!nvme_address(u"10.0.2", &address));
    assert(!nvme_address(u"10.0.2.1.", &address));
    assert(!nvme_address(u"10.0.2.256", &address));
    assert(!nvme_address(u"255.255.255.255", &address));
    assert(!nvme_address(u"0.1.2.3", &address));
    assert(!nvme_address(u"127.0.0.1", &address));
    UINT8 digest[32];
    CHAR16 hash[66] = u"0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789ABCDEF";
    assert(nvme_parse_hash(hash, digest) && digest[0] == 0x01 && digest[31] == 0xef);
    hash[64] = '1';
    assert(!nvme_parse_hash(hash, digest));
    hash[64] = 0;
    hash[5] = 'g';
    assert(!nvme_parse_hash(hash, digest));
    assert(!nvme_parse_hash(u"", digest));

    /* Independent byte pattern for the NVMe superblock check. */
    UINT32 block[1024] = {[2] = 1, [4] = 1, [6] = 0x80000001U, [8] = 0x4253584eU,
                          [9] = 4096, [10] = 120588288, [18] = 15};
    UINT64 low = 0, high = 0;
    for (unsigned i = 2; i < 1024; ++i) {
        low = (low + block[i]) % UINT32_MAX;
        high = (high + low) % UINT32_MAX;
    }
    block[0] = UINT32_MAX - (low + high) % UINT32_MAX;
    block[1] = UINT32_MAX - (low + block[0]) % UINT32_MAX;
    assert(nvme_nxsb_valid((const UINT8 *)block, 120588288));
    assert(!nvme_nxsb_valid((const UINT8 *)block, 120588287));
    block[1023] ^= 1;
    assert(!nvme_nxsb_valid((const UINT8 *)block, 120588288));
}

static void test_shell(void) {
    struct nvme_shell_request request;
    CHAR16 *args[] = {u"fs0:\\QcomMacos-Installer.efi", u"ufs", u"install", u"10.0.2.15", u"10.0.2.2",
                      u"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"};
    assert(!nvme_shell_parse(1, args, &request));
    assert(nvme_shell_parse(2, args, &request) && request.ufs && !request.mode && !request.legacy);
    assert(!nvme_shell_parse(5, args, &request));
    assert(nvme_shell_parse(6, args, &request) && request.ufs && request.mode == NVME_PLAN_INSTALL);
    assert(request.board == args[3] && request.host == args[4] && request.digest == args[5]);
    args[2] = u"repair";
    assert(nvme_shell_parse(6, args, &request) && request.mode == NVME_PLAN_REPAIR);
    args[2] = u"RESET";
    assert(nvme_shell_parse(6, args, &request) && request.ufs && request.mode == NVME_PLAN_RESET);
    args[1] = u"nvme";
    assert(nvme_shell_parse(6, args, &request) && !request.ufs && request.mode == NVME_PLAN_RESET);
    assert(nvme_shell_parse(2, args, &request) && !request.ufs && !request.mode && !request.legacy);
    args[2] = u"update";
    assert(nvme_shell_parse(6, args, &request) && !request.ufs && request.mode == NVME_PLAN_UPDATE);
    args[1] = u"ufs1";
    assert(!nvme_shell_parse(6, args, &request));
    args[1] = u"QcomMacos-Installer.efi";
    assert(!nvme_shell_parse(5, args + 1, &request));
    args[1] = u"FS0:\\EFI\\Q8BNVMEINSTALL.EFI";
    assert(nvme_shell_parse(1, args + 1, &request) && request.legacy && !request.ufs && !request.mode);
    assert(nvme_shell_parse(5, args + 1, &request) && request.legacy && request.mode == NVME_PLAN_UPDATE);
    args[2] = u"repair";
    assert(!nvme_shell_parse(5, args + 1, &request));
    args[2] = u"reset";
    assert(!nvme_shell_parse(5, args + 1, &request));
}

static void test_paths(void) {
    HARDDRIVE_DEVICE_PATH hd = {0};
    setup();
    f.disk.hd = &hd;
    reject_disk();
    setup();
    f.disk.path = NULL;
    reject_disk();
    setup();
    f.disk.parent_bytes = UINT64_MAX;
    reject_disk();
    setup();
    f.disk.path = &f.whole.ns;
    f.disk.parent_bytes = 16;
    reject_disk();
    setup();
    --f.disk.parent_bytes;
    reject_disk();
    setup();
    f.whole.root.Length[0] = 0;
    reject_disk();
    setup();
    f.whole.pci = f.whole.ns;
    reject_disk();
    setup();
    f.whole.ns.SubType = 0x19;
    reject_disk();
    setup();
    f.whole.ns.Length[0] = 12;
    reject_disk();
    setup();
    f.whole.nsid = 0;
    reject_disk();
    setup();
    f.whole.nsid = UINT32_MAX;
    reject_disk();
    setup();
    f.whole.end = f.whole.pci;
    reject_disk();
    setup();
    f.whole.end.SubType = 1;
    reject_disk();
    setup();
    f.whole.end.Length[0] = 5;
    reject_disk();
}

static void test_services(void) {
    setup();
    f.locate_status = EFI_NOT_FOUND;
    expect(EFI_NOT_FOUND, 0, 0);
    setup();
    f.locate_status = 1;
    expect(EFI_DEVICE_ERROR, 0, 0);
    setup();
    f.open_status = EFI_NOT_READY;
    expect(EFI_NOT_READY, 0, 0);
    setup();
    f.pass.Mode = NULL;
    expect(EFI_UNSUPPORTED, 0, 0);
    setup();
    f.pass.PassThru = NULL;
    expect(EFI_UNSUPPORTED, 0, 0);
    setup();
    f.mode.IoAlign = 24;
    expect(EFI_UNSUPPORTED, 0, 0);
    setup();
    f.allocate_status = EFI_OUT_OF_RESOURCES;
    expect(EFI_OUT_OF_RESOURCES, 0, 0);
    setup();
    f.allocate_status = 1;
    expect(EFI_DEVICE_ERROR, 0, 0);
}

static void test_replies(void) {
    const struct reply failures[] = {
        {.status = EFI_TIMEOUT}, {.status = 1}, {.length_delta = -1}, {.length_delta = 1},
        {.error = 1u << 17}, {.error = 1u << 25}, {.no_completion = 1}, {.no_data = 1},
        {.replace_buffer = 1}, {.replace_completion = 1}
    };
    for (unsigned i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        setup();
        f.replies[0] = failures[i];
        expect(EFI_ERROR(failures[i].status) ? failures[i].status : EFI_DEVICE_ERROR, 1, 0);
        setup();
        f.replies[1] = failures[i];
        expect(EFI_SUCCESS, 2, 0);
    }
    const UINT8 blank[] = {' ', 0, '\t', 0xff};
    for (unsigned i = 0; i < sizeof(blank); ++i) {
        setup();
        memset(f.sn, blank[i], sizeof(f.sn));
        expect(EFI_DEVICE_ERROR, 1, 0);
    }
    setup();
    f.mode.IoAlign = 0;
    f.temperature = UINT16_MAX;
    expect(EFI_SUCCESS, 2, 0);
}

int main(void) {
    test_installer();
    test_shell();
    test_controllers();
    test_qcom_macos_controller_prefix();
    test_paths();
    test_services();
    test_replies();
    printf("test_nvme_probe: %u cases passed\n", cases);
    return 0;
}
