#include "protocol.h"

#include <string.h>
#include <sys/socket.h>

static void put_u64(unsigned char *out, uint64_t value)
{
    for (int i = 7; i >= 0; i--) {
        out[i] = (unsigned char)value;
        value >>= 8;
    }
}

static uint64_t get_u64(const unsigned char *in)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; i++)
        value = (value << 8) | in[i];
    return value;
}

void encode_header(unsigned char out[HEADER_SIZE], Header h)
{
    memcpy(out, "CLP1", 4);
    out[4] = (unsigned char)h.code;
    out[5] = (unsigned char)h.kind;
    out[6] = (unsigned char)(h.name_len >> 8);
    out[7] = (unsigned char)h.name_len;
    put_u64(out + 8, h.id);
    put_u64(out + 16, h.size);
}

bool decode_header(const unsigned char in[HEADER_SIZE], Header *h)
{
    if (memcmp(in, "CLP1", 4))
        return false;
    *h = (Header){.code = in[4], .kind = in[5], .name_len = ((unsigned)in[6] << 8) | in[7],
                  .id = get_u64(in + 8), .size = get_u64(in + 16)};
    return true;
}

bool socket_address(const char *path, struct sockaddr_un *address)
{
    if (strlen(path) >= sizeof address->sun_path)
        return false;
    *address = (struct sockaddr_un){.sun_family = AF_UNIX};
    strcpy(address->sun_path, path);
    return true;
}

bool valid_request(Header h)
{
    if (h.kind || h.name_len > CLIP_NAME_MAX || h.id > INT64_MAX)
        return false;
    switch (h.code) {
    case PUSH:
    case COPY:
        return h.name_len && !h.id;
    case GET:
        return h.name_len && h.id && !h.size;
    case RESTORE:
    case DELETE:
        return !h.name_len && h.id && !h.size;
    case LIST:
    case MENU:
    case READ:
    case CLEAR:
        return !h.name_len && !h.id && !h.size;
    }
    return false;
}
