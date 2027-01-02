#ifndef QCOM_MACOS_FB_UEFI_EXT_H
#define QCOM_MACOS_FB_UEFI_EXT_H

#include "../probe/uefi.h"

typedef struct {
    UINT8 Addr[4];
} EFI_IPv4_ADDRESS;

typedef struct {
    UINT8 Addr[32];
} EFI_MAC_ADDRESS;

typedef struct _EFI_SERVICE_BINDING_PROTOCOL EFI_SERVICE_BINDING_PROTOCOL;
struct _EFI_SERVICE_BINDING_PROTOCOL {
    EFI_STATUS (*CreateChild)(EFI_SERVICE_BINDING_PROTOCOL *This, EFI_HANDLE *ChildHandle);
    EFI_STATUS (*DestroyChild)(EFI_SERVICE_BINDING_PROTOCOL *This, EFI_HANDLE ChildHandle);
};

typedef enum {
    Ip4Config2DataTypeInterfaceInfo = 0,
    Ip4Config2DataTypePolicy        = 1,
    Ip4Config2DataTypeManualAddress = 2,
    Ip4Config2DataTypeGateway       = 3,
    Ip4Config2DataTypeDnsServer     = 4,
    Ip4Config2DataTypeMaximum       = 5
} EFI_IP4_CONFIG2_DATA_TYPE;

typedef enum {
    Ip4Config2PolicyStatic = 0,
    Ip4Config2PolicyDhcp   = 1,
    Ip4Config2PolicyMax    = 2
} EFI_IP4_CONFIG2_POLICY;

typedef struct {
    EFI_IPv4_ADDRESS Address;
    EFI_IPv4_ADDRESS SubnetMask;
} EFI_IP4_CONFIG2_MANUAL_ADDRESS;

#define EFI_IP4_CONFIG2_INTERFACE_INFO_NAME_SIZE 32

typedef struct {
    CHAR16            Name[EFI_IP4_CONFIG2_INTERFACE_INFO_NAME_SIZE];
    UINT8             IfType;
    UINT32            HwAddressSize;
    EFI_MAC_ADDRESS   HwAddress;
    EFI_IPv4_ADDRESS  StationAddress;
    EFI_IPv4_ADDRESS  SubnetMask;
    UINT32            RouteTableSize;
    void             *RouteTable;
} EFI_IP4_CONFIG2_INTERFACE_INFO;

typedef struct _EFI_IP4_CONFIG2_PROTOCOL EFI_IP4_CONFIG2_PROTOCOL;
struct _EFI_IP4_CONFIG2_PROTOCOL {
    EFI_STATUS (*SetData)(EFI_IP4_CONFIG2_PROTOCOL *This, EFI_IP4_CONFIG2_DATA_TYPE DataType, UINTN DataSize, void *Data);
    EFI_STATUS (*GetData)(EFI_IP4_CONFIG2_PROTOCOL *This, EFI_IP4_CONFIG2_DATA_TYPE DataType, UINTN *DataSize, void *Data);
    EFI_STATUS (*RegisterDataNotify)(EFI_IP4_CONFIG2_PROTOCOL *This, EFI_IP4_CONFIG2_DATA_TYPE DataType, EFI_EVENT Event);
    EFI_STATUS (*UnregisterDataNotify)(EFI_IP4_CONFIG2_PROTOCOL *This, EFI_IP4_CONFIG2_DATA_TYPE DataType, EFI_EVENT Event);
};

typedef struct {
    BOOLEAN          UseDefaultAddress;
    EFI_IPv4_ADDRESS StationAddress;
    EFI_IPv4_ADDRESS SubnetMask;
    UINT16           StationPort;
    EFI_IPv4_ADDRESS RemoteAddress;
    UINT16           RemotePort;
    BOOLEAN          ActiveFlag;
} EFI_TCP4_ACCESS_POINT;

typedef struct {
    UINT32  ReceiveBufferSize;
    UINT32  SendBufferSize;
    UINT32  MaxSynBackLog;
    UINT32  ConnectionTimeout;
    UINT32  DataRetries;
    UINT32  FinTimeout;
    UINT32  TimeWaitTimeout;
    UINT32  KeepAliveProbes;
    UINT32  KeepAliveTime;
    UINT32  KeepAliveInterval;
    BOOLEAN EnableNagle;
    BOOLEAN EnableTimeStamp;
    BOOLEAN EnableWindowScaling;
    BOOLEAN EnableSelectiveAck;
    BOOLEAN EnablePathMtuDiscovery;
} EFI_TCP4_OPTION;

typedef struct {
    UINT8                  TypeOfService;
    UINT8                  TimeToLive;
    EFI_TCP4_ACCESS_POINT  AccessPoint;
    EFI_TCP4_OPTION       *ControlOption;
} EFI_TCP4_CONFIG_DATA;

typedef enum {
    Tcp4StateClosed      = 0,
    Tcp4StateListen      = 1,
    Tcp4StateSynSent     = 2,
    Tcp4StateSynReceived = 3,
    Tcp4StateEstablished = 4,
    Tcp4StateFinWait1    = 5,
    Tcp4StateFinWait2    = 6,
    Tcp4StateClosing     = 7,
    Tcp4StateTimeWait    = 8,
    Tcp4StateCloseWait   = 9,
    Tcp4StateLastAck     = 10
} EFI_TCP4_CONNECTION_STATE;

typedef struct {
    EFI_EVENT  Event;
    EFI_STATUS Status;
} EFI_TCP4_COMPLETION_TOKEN;

typedef struct {
    EFI_TCP4_COMPLETION_TOKEN CompletionToken;
    EFI_HANDLE                NewChildHandle;
} EFI_TCP4_LISTEN_TOKEN;

typedef struct {
    UINT32 FragmentLength;
    void  *FragmentBuffer;
} EFI_TCP4_FRAGMENT_DATA;

typedef struct {
    BOOLEAN                UrgentFlag;
    UINT32                 DataLength;
    UINT32                 FragmentCount;
    EFI_TCP4_FRAGMENT_DATA FragmentTable[1];
} EFI_TCP4_RECEIVE_DATA;

typedef struct {
    BOOLEAN                Push;
    BOOLEAN                Urgent;
    UINT32                 DataLength;
    UINT32                 FragmentCount;
    EFI_TCP4_FRAGMENT_DATA FragmentTable[1];
} EFI_TCP4_TRANSMIT_DATA;

typedef struct {
    EFI_TCP4_COMPLETION_TOKEN CompletionToken;
    union {
        EFI_TCP4_RECEIVE_DATA  *RxData;
        EFI_TCP4_TRANSMIT_DATA *TxData;
    } Packet;
} EFI_TCP4_IO_TOKEN;

typedef struct {
    EFI_TCP4_COMPLETION_TOKEN CompletionToken;
    BOOLEAN                   AbortOnClose;
} EFI_TCP4_CLOSE_TOKEN;

typedef struct _EFI_TCP4_PROTOCOL EFI_TCP4_PROTOCOL;
struct _EFI_TCP4_PROTOCOL {
    EFI_STATUS (*GetModeData)(EFI_TCP4_PROTOCOL *This, EFI_TCP4_CONNECTION_STATE *Tcp4State,
                              EFI_TCP4_CONFIG_DATA *Tcp4ConfigData, void *Ip4ModeData,
                              void *MnpConfigData, void *SnpModeData);
    EFI_STATUS (*Configure)(EFI_TCP4_PROTOCOL *This, EFI_TCP4_CONFIG_DATA *TcpConfigData);
    EFI_STATUS (*Routes)(EFI_TCP4_PROTOCOL *This, BOOLEAN DeleteRoute,
                         EFI_IPv4_ADDRESS *SubnetAddress, EFI_IPv4_ADDRESS *SubnetMask,
                         EFI_IPv4_ADDRESS *GatewayAddress);
    void *Connect;
    EFI_STATUS (*Accept)(EFI_TCP4_PROTOCOL *This, EFI_TCP4_LISTEN_TOKEN *ListenToken);
    EFI_STATUS (*Transmit)(EFI_TCP4_PROTOCOL *This, EFI_TCP4_IO_TOKEN *Token);
    EFI_STATUS (*Receive)(EFI_TCP4_PROTOCOL *This, EFI_TCP4_IO_TOKEN *Token);
    EFI_STATUS (*Close)(EFI_TCP4_PROTOCOL *This, EFI_TCP4_CLOSE_TOKEN *CloseToken);
    EFI_STATUS (*Cancel)(EFI_TCP4_PROTOCOL *This, EFI_TCP4_COMPLETION_TOKEN *Token);
    EFI_STATUS (*Poll)(EFI_TCP4_PROTOCOL *This);
};

#define SCAN_NULL 0x0000
#define SCAN_ESC  0x0017

typedef struct {
    UINT16 ScanCode;
    CHAR16 UnicodeChar;
} EFI_INPUT_KEY;

typedef struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
    EFI_STATUS (*Reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, BOOLEAN ExtendedVerification);
    EFI_STATUS (*ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, EFI_INPUT_KEY *Key);
    EFI_EVENT WaitForKey;
};

#pragma pack(push, 1)
typedef struct {
    UINT8 Type;
    UINT8 SubType;
    UINT8 Length[2];
} EFI_DEVICE_PATH_PROTOCOL;

typedef struct {
    EFI_DEVICE_PATH_PROTOCOL Header;
    UINT32 PartitionNumber;
    UINT64 PartitionStart;
    UINT64 PartitionSize;
    UINT8  Signature[16];
    UINT8  MBRType;
    UINT8  SignatureType;
} HARDDRIVE_DEVICE_PATH;
#pragma pack(pop)

_Static_assert(sizeof(HARDDRIVE_DEVICE_PATH) == 42, "HARDDRIVE_DEVICE_PATH must be 42 bytes");

#define END_DEVICE_PATH_TYPE             0x7f
#define MEDIA_DEVICE_PATH                0x04
#define MEDIA_HARDDRIVE_DP               0x01
#define SIGNATURE_TYPE_GUID              0x02

static inline UINT16 dp_node_len(const EFI_DEVICE_PATH_PROTOCOL *dp) {
    return (UINT16)dp->Length[0] | ((UINT16)dp->Length[1] << 8);
}

static inline const EFI_DEVICE_PATH_PROTOCOL *dp_next_node(const EFI_DEVICE_PATH_PROTOCOL *dp) {
    return (const EFI_DEVICE_PATH_PROTOCOL *)((const UINT8 *)dp + dp_node_len(dp));
}

static const EFI_GUID gUniXNULoaderProtocolGuid =
    {0x0f0a492e, 0x5a6a, 0x49f6, {0xa1, 0xbf, 0x74, 0x3c, 0x87, 0xab, 0x1c, 0xfe}};

typedef struct {
    EFI_HANDLE    Volume;
    const CHAR16 *KernelPath;
    const CHAR16 *BootArgs;
    void         *DeviceTree;
    UINTN         DeviceTreeSize;
    void         *Ramdisk;
    UINTN         RamdiskSize;
    const void   *Kexts;
    UINTN         KextCount;
} UNIXNU_LOADER_BOOT_REQUEST;

typedef struct _UNIXNU_LOADER_PROTOCOL UNIXNU_LOADER_PROTOCOL;
typedef EFI_STATUS (*UNIXNU_LOADER_BOOT)(
    UNIXNU_LOADER_PROTOCOL *This,
    const UNIXNU_LOADER_BOOT_REQUEST *Request
);

struct _UNIXNU_LOADER_PROTOCOL {
    UINT32 Revision;
    UINT32 Pad;
    UNIXNU_LOADER_BOOT Boot;
};

#endif
