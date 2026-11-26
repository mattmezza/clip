#ifndef CLIP_PROTOCOL_H
#define CLIP_PROTOCOL_H

#include "clip.h"
#include <sys/un.h>

#define HEADER_SIZE 24

enum Operation { PUSH = 1, COPY, LIST, MENU, GET, RESTORE, READ, CLEAR, DELETE };
enum Status { OK = 0, INVALID, NOT_FOUND, FAILED, UNAVAILABLE };
enum Body { NO_BODY = 0, JSON, BINARY, MENU_LINES, ERROR_TEXT };

typedef struct {
    unsigned code, kind, name_len;
    uint64_t id, size;
} Header;

void encode_header(unsigned char out[HEADER_SIZE], Header header);
bool decode_header(const unsigned char in[HEADER_SIZE], Header *header);
bool socket_address(const char *path, struct sockaddr_un *address);
bool valid_request(Header header);

#endif
