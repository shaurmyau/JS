#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

#include <errno.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define MCPFD_MAGIC 0x4d435046u /* "MCPF" */
#define MCPFD_VERSION 1u
#define MCPFD_MODE_A 1u
#define MCPFD_MODE_B 2u

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t mode;
    uint32_t header_len;
    uint32_t leftover_len;
    uint32_t route_id;
} __attribute__((packed)) ngx_http_mcp_fd_frame_t;

typedef struct {
    ngx_str_t method;
    ngx_uint_t id;
} ngx_http_mcp_fd_route_t;

typedef struct {
    ngx_str_t socket_path;
    ngx_uint_t mode;
    ngx_array_t *routes;
} ngx_http_mcp_fd_loc_conf_t;

static int ngx_http_mcp_fd_channel = -1;
static u_char ngx_http_mcp_fd_channel_path[sizeof(((struct sockaddr_un *) 0)->sun_path)];
static size_t ngx_http_mcp_fd_channel_path_len;

static ngx_int_t ngx_http_mcp_fd_handler(ngx_http_request_t *r);
static void *ngx_http_mcp_fd_create_loc_conf(ngx_conf_t *cf);
static char *ngx_http_mcp_fd_pass(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *ngx_http_mcp_fd_variant(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *ngx_http_mcp_fd_route_method(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static ngx_table_elt_t *ngx_http_mcp_fd_find_header(ngx_http_request_t *r, const char *name);
static ngx_int_t ngx_http_mcp_fd_connect(ngx_http_mcp_fd_loc_conf_t *conf);
static ngx_uint_t ngx_http_mcp_fd_route_id(ngx_http_mcp_fd_loc_conf_t *conf, ngx_str_t method);
static ngx_int_t ngx_http_mcp_fd_send(ngx_http_request_t *r, ngx_http_mcp_fd_loc_conf_t *conf);
static ngx_int_t ngx_http_mcp_fd_build_headers(ngx_http_request_t *r, u_char **data, size_t *len);

static ngx_command_t ngx_http_mcp_fd_commands[] = {
    { ngx_string("mcp_fd_pass"),
      NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_http_mcp_fd_pass,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },
    { ngx_string("mcp_fd_variant"),
      NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_http_mcp_fd_variant,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },
    { ngx_string("mcp_fd_route_method"),
      NGX_HTTP_LOC_CONF|NGX_CONF_TAKE2,
      ngx_http_mcp_fd_route_method,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },
    ngx_null_command
};

static ngx_http_module_t ngx_http_mcp_fd_module_ctx = {
    NULL,                              /* preconfiguration */
    NULL,                              /* postconfiguration */
    NULL,                              /* create main configuration */
    NULL,                              /* init main configuration */
    NULL,                              /* create server configuration */
    NULL,                              /* merge server configuration */
    ngx_http_mcp_fd_create_loc_conf,   /* create location configuration */
    NULL                               /* merge location configuration */
};

ngx_module_t ngx_http_mcp_fd_module = {
    NGX_MODULE_V1,
    &ngx_http_mcp_fd_module_ctx,
    ngx_http_mcp_fd_commands,
    NGX_HTTP_MODULE,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
    NGX_MODULE_V1_PADDING
};

static void *
ngx_http_mcp_fd_create_loc_conf(ngx_conf_t *cf)
{
    ngx_http_mcp_fd_loc_conf_t *conf;

    conf = ngx_pcalloc(cf->pool, sizeof(ngx_http_mcp_fd_loc_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    conf->mode = NGX_CONF_UNSET_UINT;
    conf->routes = ngx_array_create(cf->pool, 4, sizeof(ngx_http_mcp_fd_route_t));
    if (conf->routes == NULL) {
        return NULL;
    }

    return conf;
}

static char *
ngx_http_mcp_fd_pass(ngx_conf_t *cf, ngx_command_t *cmd, void *data)
{
    ngx_http_mcp_fd_loc_conf_t *conf = data;
    ngx_http_core_loc_conf_t *clcf;
    ngx_str_t *value;

    (void) cmd;
    value = cf->args->elts;
    if (value[1].len < sizeof("unix:") - 1
        || ngx_strncmp(value[1].data, "unix:", sizeof("unix:") - 1) != 0)
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "mcp_fd_pass expects a unix:/path socket");
        return NGX_CONF_ERROR;
    }

    conf->socket_path.data = value[1].data + sizeof("unix:") - 1;
    conf->socket_path.len = value[1].len - (sizeof("unix:") - 1);
    if (conf->socket_path.len == 0
        || conf->socket_path.len >= sizeof(((struct sockaddr_un *) 0)->sun_path))
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0, "invalid MCP Unix socket path");
        return NGX_CONF_ERROR;
    }

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    clcf->handler = ngx_http_mcp_fd_handler;
    return NGX_CONF_OK;
}

static char *
ngx_http_mcp_fd_variant(ngx_conf_t *cf, ngx_command_t *cmd, void *data)
{
    ngx_http_mcp_fd_loc_conf_t *conf = data;
    ngx_str_t *value = cf->args->elts;
    (void) cmd;

    if (value[1].len == 1 && value[1].data[0] == 'a') {
        conf->mode = MCPFD_MODE_A;
        return NGX_CONF_OK;
    }
    if (value[1].len == 1 && value[1].data[0] == 'b') {
        conf->mode = MCPFD_MODE_B;
        return NGX_CONF_OK;
    }

    ngx_conf_log_error(NGX_LOG_EMERG, cf, 0, "mcp_fd_variant must be a or b");
    return NGX_CONF_ERROR;
}

static char *
ngx_http_mcp_fd_route_method(ngx_conf_t *cf, ngx_command_t *cmd, void *data)
{
    ngx_http_mcp_fd_loc_conf_t *conf = data;
    ngx_http_mcp_fd_route_t *route;
    ngx_str_t *value = cf->args->elts;
    ngx_int_t id;
    (void) cmd;

    id = ngx_atoi(value[2].data, value[2].len);
    if (id == NGX_ERROR || id < 1 || id > 65535) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "mcp_fd_route_method id must be in 1..65535");
        return NGX_CONF_ERROR;
    }

    route = ngx_array_push(conf->routes);
    if (route == NULL) {
        return NGX_CONF_ERROR;
    }
    route->method = value[1];
    route->id = (ngx_uint_t) id;
    return NGX_CONF_OK;
}

static ngx_table_elt_t *
ngx_http_mcp_fd_find_header(ngx_http_request_t *r, const char *name)
{
    ngx_list_part_t *part;
    ngx_table_elt_t *header;
    ngx_uint_t i;
    size_t name_len = ngx_strlen(name);

    part = &r->headers_in.headers.part;
    header = part->elts;
    for (i = 0; ; i++) {
        if (i >= part->nelts) {
            if (part->next == NULL) {
                break;
            }
            part = part->next;
            header = part->elts;
            i = 0;
        }
        if (header[i].key.len == name_len
            && ngx_strncasecmp(header[i].key.data, (u_char *) name, name_len) == 0)
        {
            return &header[i];
        }
    }
    return NULL;
}

static ngx_uint_t
ngx_http_mcp_fd_route_id(ngx_http_mcp_fd_loc_conf_t *conf, ngx_str_t method)
{
    ngx_uint_t i;
    ngx_http_mcp_fd_route_t *routes;

    if (conf->routes == NULL) {
        return 0;
    }
    routes = conf->routes->elts;
    for (i = 0; i < conf->routes->nelts; i++) {
        if (routes[i].method.len == method.len
            && ngx_strncmp(routes[i].method.data, method.data, method.len) == 0)
        {
            return routes[i].id;
        }
    }
    return 0;
}

static ngx_int_t
ngx_http_mcp_fd_connect(ngx_http_mcp_fd_loc_conf_t *conf)
{
    int fd, flags;
    struct sockaddr_un address;
    u_char path[sizeof(address.sun_path)];

    if (ngx_http_mcp_fd_channel != -1
        && ngx_http_mcp_fd_channel_path_len == conf->socket_path.len
        && ngx_memcmp(ngx_http_mcp_fd_channel_path, conf->socket_path.data,
                      conf->socket_path.len) == 0)
    {
        return NGX_OK;
    }

    if (ngx_http_mcp_fd_channel != -1) {
        close(ngx_http_mcp_fd_channel);
        ngx_http_mcp_fd_channel = -1;
    }

    ngx_memzero(&address, sizeof(address));
    address.sun_family = AF_UNIX;
    ngx_memcpy(path, conf->socket_path.data, conf->socket_path.len);
    path[conf->socket_path.len] = '\0';
    ngx_memcpy(address.sun_path, path, conf->socket_path.len + 1);

    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd == -1) {
        return NGX_ERROR;
    }
    if (connect(fd, (struct sockaddr *) &address,
                offsetof(struct sockaddr_un, sun_path) + conf->socket_path.len + 1) == -1)
    {
        close(fd);
        return NGX_ERROR;
    }

    flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
        close(fd);
        return NGX_ERROR;
    }

    ngx_http_mcp_fd_channel = fd;
    ngx_memcpy(ngx_http_mcp_fd_channel_path, path, conf->socket_path.len + 1);
    ngx_http_mcp_fd_channel_path_len = conf->socket_path.len;
    return NGX_OK;
}

static ngx_int_t
ngx_http_mcp_fd_build_headers(ngx_http_request_t *r, u_char **data, size_t *len)
{
    ngx_list_part_t *part;
    ngx_table_elt_t *header;
    ngx_uint_t i;
    size_t size;
    u_char *p;

    size = r->method_name.len + 1 + r->unparsed_uri.len + 1
           + r->http_protocol.len + 4;

    part = &r->headers_in.headers.part;
    for (i = 0; ; i++) {
        if (i >= part->nelts) {
            if (part->next == NULL) break;
            part = part->next;
            header = part->elts;
            i = 0;
        } else {
            header = part->elts;
        }

        if (header[i].hash == 0) continue;
        if (header[i].key.len > SIZE_MAX - size - 4
            || header[i].value.len > SIZE_MAX - size - header[i].key.len - 4) {
            return NGX_ERROR;
        }
        size += header[i].key.len + 2 + header[i].value.len + 2;
    }

    if (size > 65536u) return NGX_ERROR;
    p = ngx_pnalloc(r->pool, size);
    if (p == NULL) return NGX_ERROR;

    p = ngx_cpymem(p, r->method_name.data, r->method_name.len);
    *p++ = ' ';
    p = ngx_cpymem(p, r->unparsed_uri.data, r->unparsed_uri.len);
    *p++ = ' ';
    p = ngx_cpymem(p, r->http_protocol.data, r->http_protocol.len);
    *p++ = '\r';
    *p++ = '\n';

    part = &r->headers_in.headers.part;
    for (i = 0; ; i++) {
        if (i >= part->nelts) {
            if (part->next == NULL) break;
            part = part->next;
            header = part->elts;
            i = 0;
        } else {
            header = part->elts;
        }

        if (header[i].hash == 0) continue;
        p = ngx_cpymem(p, header[i].key.data, header[i].key.len);
        *p++ = ':';
        *p++ = ' ';
        p = ngx_cpymem(p, header[i].value.data, header[i].value.len);
        *p++ = '\r';
        *p++ = '\n';
    }

    *p++ = '\r';
    *p++ = '\n';
    *data = p - size;
    *len = size;
    return NGX_OK;
}

static ngx_int_t
ngx_http_mcp_fd_send(ngx_http_request_t *r, ngx_http_mcp_fd_loc_conf_t *conf)
{
    ngx_connection_t *c = r->connection;
    ngx_buf_t *b = r->header_in;
    ngx_table_elt_t *method;
    u_char *header_block;
    ngx_http_mcp_fd_frame_t frame;
    struct msghdr msg;
    struct iovec iov[3];
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int))];
    } control;
    struct cmsghdr *cmsg;
    size_t header_len, leftover_len;
    ssize_t sent;
    ngx_uint_t route_id = 0;

    if (b == NULL || b->last < b->pos) {
        return NGX_ERROR;
    }

    /*
     * Nginx's HTTP parser mutates bytes in header_in while tokenizing fields.
     * Rebuild a canonical HTTP/1.x header block from the parsed request and
     * headers instead of replaying the modified input buffer.
     */
    if (ngx_http_mcp_fd_build_headers(r, &header_block, &header_len) != NGX_OK) {
        return NGX_ERROR;
    }
    leftover_len = (size_t) (b->last - b->pos);
    if (header_len > UINT32_MAX || leftover_len > UINT32_MAX
        || sizeof(frame) + header_len + leftover_len > 65536u) {
        return NGX_ERROR;
    }

    method = ngx_http_mcp_fd_find_header(r, "Mcp-Method");
    if (method != NULL) {
        route_id = ngx_http_mcp_fd_route_id(conf, method->value);
    }

    frame.magic = htonl(MCPFD_MAGIC);
    frame.version = htons(MCPFD_VERSION);
    frame.mode = htons((uint16_t) (conf->mode == NGX_CONF_UNSET_UINT
                                   ? MCPFD_MODE_B : conf->mode));
    frame.header_len = htonl((uint32_t) header_len);
    frame.leftover_len = htonl((uint32_t) leftover_len);
    frame.route_id = htonl((uint32_t) route_id);

    ngx_memzero(&msg, sizeof(msg));
    ngx_memzero(&control, sizeof(control));
    iov[0].iov_base = &frame;
    iov[0].iov_len = sizeof(frame);
    iov[1].iov_base = header_block;
    iov[1].iov_len = header_len;
    iov[2].iov_base = b->pos;
    iov[2].iov_len = leftover_len;
    msg.msg_iov = iov;
    msg.msg_iovlen = 3;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof(control.bytes);

    cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    ngx_memcpy(CMSG_DATA(cmsg), &c->fd, sizeof(int));

    if (ngx_http_mcp_fd_connect(conf) != NGX_OK) {
        return NGX_ERROR;
    }

    sent = sendmsg(ngx_http_mcp_fd_channel, &msg,
#ifdef MSG_NOSIGNAL
                   MSG_DONTWAIT | MSG_NOSIGNAL
#else
                   MSG_DONTWAIT
#endif
    );
    if (sent == -1) {
        if (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN) {
            close(ngx_http_mcp_fd_channel);
            ngx_http_mcp_fd_channel = -1;
            if (ngx_http_mcp_fd_connect(conf) == NGX_OK) {
                sent = sendmsg(ngx_http_mcp_fd_channel, &msg,
#ifdef MSG_NOSIGNAL
                               MSG_DONTWAIT | MSG_NOSIGNAL
#else
                               MSG_DONTWAIT
#endif
                );
            }
        }
    }

    if (sent == -1) {
        return NGX_ERROR;
    }
    if ((size_t) sent != sizeof(frame) + header_len + leftover_len) {
        return NGX_ERROR;
    }

    return NGX_OK;
}

static ngx_int_t
ngx_http_mcp_fd_handler(ngx_http_request_t *r)
{
    ngx_http_mcp_fd_loc_conf_t *conf;
    conf = ngx_http_get_module_loc_conf(r, ngx_http_mcp_fd_module);
    if (conf->socket_path.len == 0) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }
    if (r->method != NGX_HTTP_POST) {
        return NGX_HTTP_NOT_ALLOWED;
    }
    /* SCM_RIGHTS transfers a TCP socket, not an HTTP/2 stream. */
    if (r->http_version != NGX_HTTP_VERSION_10
        && r->http_version != NGX_HTTP_VERSION_11)
    {
        return NGX_HTTP_VERSION_NOT_SUPPORTED;
    }
#if (NGX_SSL)
    /* The handed-off descriptor carries TLS ciphertext after Nginx termination. */
    if (r->connection->ssl != NULL) {
        return NGX_HTTP_NOT_IMPLEMENTED;
    }
#endif
    if (ngx_http_mcp_fd_send(r, conf) != NGX_OK) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, ngx_errno,
                      "mcp_fd: failed to pass client socket to Node.js");
        return NGX_HTTP_SERVICE_UNAVAILABLE;
    }

    /*
     * SCM_RIGHTS created a second descriptor for Node.js. Finalize this
     * request with Nginx's internal close status so Nginx closes only its
     * own descriptor; the duplicated descriptor remains valid in Node.js.
     */
    /*
     * Do not let Nginx reuse this HTTP/1.x connection or linger-read its body:
     * Node owns the duplicated descriptor and is the only process allowed to
     * consume the remaining request bytes after the handoff.
     */
    r->keepalive = 0;
    r->lingering_close = 0;
    r->reading_body = 0;
    r->discard_body = 0;
    r->header_in->pos = r->header_in->last;
    r->connection->read->ready = 0;
    r->connection->pipeline = 0;

    /*
     * NGX_DONE finalizes the HTTP request without NGX_HTTP_CLOSE's timed-out
     * termination path. With body/lingering state cleared, Nginx closes only
     * its own descriptor; the SCM_RIGHTS duplicate remains usable by Node.
     */
    ngx_http_finalize_request(r, NGX_DONE);
    return NGX_DONE;
}
