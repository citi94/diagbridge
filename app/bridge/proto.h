/* Wire protocol between RTUS64.dll (inside Wine) and hexcand (native macOS).
 * Little-endian, one request -> one response, over TCP 127.0.0.1:HEXCAN_PORT.
 * Request:  u32 cmd, u32 len, payload[len]
 * Response: i32 status (FT_STATUS), u32 len, payload[len]                  */
#ifndef HEXCAN_PROTO_H
#define HEXCAN_PROTO_H
#include <stdint.h>

#define HEXCAN_PORT 47124

enum {
    C_LIST = 1,     /* -> n * struct hc_dev                                   */
    C_OPEN_INDEX,   /* u32 index                     -> u32 token              */
    C_OPEN_SERIAL,  /* char serial[]                 -> u32 token              */
    C_OPEN_DESC,    /* char desc[]                   -> u32 token              */
    C_OPEN_LOC,     /* u32 locid                     -> u32 token              */
    C_ATTACH,       /* u32 token (second connection, used for event waits)   */
    C_CLOSE,
    C_WRITE,        /* data                          -> u32 written            */
    C_READ,         /* u32 n, u32 timeout_ms (0=inf) -> data (may be short)    */
    C_STATUS,       /* -> u32 rxq, u32 modem|line<<8                           */
    C_CTRL,         /* u8 type,u8 req,u16 val,u16 idx,u16 len,[out data] -> [in data] */
    C_WAITRX,       /* u32 timeout_ms -> u32 rxq (returns when rxq>0 or modem change) */
    C_INFO,         /* -> struct hc_dev of the open device                    */
};

#pragma pack(push, 1)
typedef struct {
    uint32_t flags;   /* bit0 = opened */
    uint32_t type;    /* FT_DEVICE_* */
    uint32_t id;      /* VID<<16 | PID */
    uint32_t locid;
    char serial[16];
    char desc[64];
} hc_dev;
#pragma pack(pop)

#define FT_OK 0
#define FT_INVALID_HANDLE 1
#define FT_DEVICE_NOT_FOUND 2
#define FT_DEVICE_NOT_OPENED 3
#define FT_IO_ERROR 4
#define FT_INVALID_PARAMETER 6
#define FT_OTHER_ERROR 15
#define FT_NOT_SUPPORTED 17

#endif
