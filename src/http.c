#include <ctype.h>
#include <errno.h>
#include <string.h>

#include <net/http_client.h>
#include <zephyr/logging/log.h>

#include "http.h"

LOG_MODULE_REGISTER(http);

#define HTTP_TIMEOUT_SEC 10

int http_endpoint_init_host(struct http_endpoint* ep, const char* host, uint16_t port){
    if(!ep){return -EINVAL;}
    memset(ep, 0, sizeof(*ep));
    if(!host || !host[0] || !port || strpbrk(host, " \t\r\n")){return -EINVAL;}

    ep->host = host;
    ep->addr.sin_family = AF_INET;
    ep->addr.sin_port = htons(port);
    return 0;
}

int http_endpoint_init_ip(struct http_endpoint* ep, const char* ip, uint16_t port){
    int ret = http_endpoint_init_host(ep, ip, port);
    if(ret){return ret;}

    if(inet_pton(AF_INET, ip, &ep->addr.sin_addr) != 1){
        ep->host = NULL;
        return -EINVAL;
    }
    ep->literal_ip = true;
    ep->addr_valid = true;
    return 0;
}

static int resolve_endpoint(struct http_endpoint* ep){
    if(ep->addr_valid){return 0;}

    static const struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo* res = NULL;
    int ret = getaddrinfo(ep->host, NULL, &hints, &res);
    if(ret || !res){
        LOG_ERR("HTTP DNS lookup failed (%d)", ret);
        return -ENOENT;
    }

    for(const struct addrinfo* ai = res; ai; ai = ai->ai_next){
        if(ai->ai_family == AF_INET && ai->ai_addr && ai->ai_addrlen >= sizeof(ep->addr)){
            ep->addr.sin_addr = ((const struct sockaddr_in*)ai->ai_addr)->sin_addr;
            ep->addr_valid = true;
            break;
        }
    }
    freeaddrinfo(res);
    if(!ep->addr_valid){
        LOG_ERR("HTTP DNS lookup returned no IPv4 address");
        return -ENOENT;
    }
    return 0;
}

/* In NCS 2.1.0 only the parser's on_body callback excludes chunk framing.
 * Recover the request context the same way as Zephyr's HTTP client.
 */
static int on_body(struct http_parser* parser, const char* data, size_t len){
    const struct http_request* req = CONTAINER_OF(parser, struct http_request, internal.parser);
    struct http_endpoint* ep = req->internal.user_data;

    size_t available = sizeof(ep->body) - 1 - ep->body_len;
    if(len > available){
        ep->truncated = true;
        len = available;
    }
    memcpy(ep->body + ep->body_len, data, len);
    ep->body_len += len;
    ep->body[ep->body_len] = '\0';
    return 0;
}

/* We send one GET per connection. Stop at its message boundary even if the
 * same read contains another response.
 */
static int on_message_complete(struct http_parser* parser){
    http_parser_pause(parser, 1);
    return 0;
}

static void response_cb(struct http_response* rsp, enum http_final_call final_data, void* user_data){
    struct http_endpoint* ep = user_data;
    /* Zephyr also reports HTTP_DATA_FINAL when the peer closes early. */
    if(final_data == HTTP_DATA_FINAL && rsp->message_complete){
        ep->status = rsp->http_status_code;
    }
}

static int do_request(int sock, struct http_endpoint* ep, const char* path){
    static const struct http_parser_settings callbacks = {
        .on_body = on_body,
        .on_message_complete = on_message_complete,
    };
    struct http_request req = {
        .method = HTTP_GET,
        .url = path,
        .host = ep->host,
        .protocol = "HTTP/1.1",
        .http_cb = &callbacks,
        .response = response_cb,
        .recv_buf = ep->recv_buf,
        .recv_buf_len = sizeof(ep->recv_buf),
    };

    /* NCS 2.1.0's delayed timeout uses shutdown(), which the nRF91 socket
     * offload driver lacks. The modem enforces the socket timeouts instead.
     */
    errno = 0;
    int ret = http_client_req(sock, &req, SYS_FOREVER_MS, ep);
    if(ret >= 0 && ep->status){return 0;}

    /* The client can return bytes sent even if recv failed. A completed
     * response is required. Only use errno to describe a missing response.
     */
    if(ret >= 0){ret = errno ? -errno : -EIO;}
    if(ret == -EAGAIN || ret == -EWOULDBLOCK){return -ETIMEDOUT;}
    return ret;
}

static void clear_response(struct http_endpoint* ep){
    ep->status = 0;
    ep->truncated = false;
    ep->body_len = 0;
    ep->body[0] = '\0';
}

int http_get(struct http_endpoint* ep, const char* path){
    if(!ep){return -EINVAL;}
    clear_response(ep);
    if(!ep->host || !path || path[0] != '/' || strpbrk(path, " \t\r\n")){return -EINVAL;}

    int ret = resolve_endpoint(ep);
    if(ret){return ret;}

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if(sock < 0){
        ret = -errno;
        LOG_ERR("HTTP socket failed (%d)", ret);
        return ret;
    }

    const struct timeval timeout = {.tv_sec = HTTP_TIMEOUT_SEC};
    if(setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
       setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0){
        ret = -errno;
        LOG_ERR("HTTP socket timeout setup failed (%d)", ret);
        close(sock);
        return ret;
    }

    if(connect(sock, (struct sockaddr*)&ep->addr, sizeof(ep->addr)) < 0){
        ret = -errno;
        LOG_ERR("HTTP connect failed (%d)", ret);
    }else{
        ret = do_request(sock, ep, path);
        if(ret){LOG_ERR("HTTP request failed (%d)", ret);}
    }
    close(sock);

    if(ret){
        /* Retry DNS on the next poll. Never reconnect during this wake cycle. */
        ep->addr_valid = ep->literal_ip;
        clear_response(ep);
    }
    return ret;
}

char* http_body(struct http_endpoint* ep){
    return ep->body;
}

int http_get_uint32(struct http_endpoint* ep, const char* path, uint32_t* value){
    if(!value){return -EINVAL;}
    int ret = http_get(ep, path);
    if(ret){return ret;}

    if(ep->status < 200 || ep->status >= 300){
        LOG_ERR("HTTP counter returned status %u", (unsigned int)ep->status);
        return -EIO;
    }
    if(ep->truncated){return -EMSGSIZE;}

    const unsigned char* p = (const unsigned char*)ep->body;
    const unsigned char* end = p + ep->body_len;
    while(p < end && isspace(*p)){p++;}
    if(p == end || !isdigit(*p)){return -EINVAL;}

    uint32_t count = 0;
    while(p < end && isdigit(*p)){
        uint32_t digit = *p++ - '0';
        if(count > (UINT32_MAX - digit)/10){return -ERANGE;}
        count = count*10 + digit;
    }

    while(p < end && isspace(*p)){p++;}
    if(p != end){return -EINVAL;}

    *value = count;
    return 0;
}
