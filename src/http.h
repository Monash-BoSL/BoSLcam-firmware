#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <net/socket.h>

/* Zephyr reuses the receive buffer. Keep only the decoded counter and whitespace. */
#define HTTP_RECV_BUF_SIZE 512
#define HTTP_BODY_SIZE 32

struct http_endpoint {
    const char* host;
    struct sockaddr_in addr;
    bool addr_valid;
    bool literal_ip;

    uint8_t recv_buf[HTTP_RECV_BUF_SIZE];
    char body[HTTP_BODY_SIZE];
    size_t body_len;
    uint16_t status;
    bool truncated;
};

int http_endpoint_init_ip(struct http_endpoint* ep,
                          const char* ip,
                          uint16_t port);

int http_endpoint_init_host(struct http_endpoint* ep,
                            const char* host,
                            uint16_t port);

int http_get(struct http_endpoint* ep, const char* path);

char *http_body(struct http_endpoint* ep);

/******************************************************************************/
/* HELPERS                                                                    */
/******************************************************************************/

int http_get_uint32(struct http_endpoint* ep,
                    const char* path,
                    uint32_t* value);
