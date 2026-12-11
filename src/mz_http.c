#define _POSIX_C_SOURCE 200809L
#include "mz_http.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define HEADER_LIMIT (64u * 1024u)
#define BODY_LIMIT (1024u * 1024u)
#define REQUEST_LIMIT (HEADER_LIMIT + BODY_LIMIT + 1u)
#define ROUTE_LIMIT 256
#define IO_TIMEOUT_SECONDS 10

typedef struct {
    char method[16];
    char path[2048];
    mz_http_handler handler;
} route_entry;

struct mz_http_server {
    char host[64];
    unsigned short port;
    int listen_fd;
    volatile sig_atomic_t stopping;
    route_entry routes[ROUTE_LIMIT];
    size_t route_count;
    mz_http_handler dynamic_handler;   /* fallback for unmatched routes */
};

typedef struct {
    char *storage;
    mz_http_header headers[MZ_HTTP_MAX_HEADERS];
    size_t header_count;
    char client_ip[64];
    mz_http_request request;
} parsed_request;

static mz_http_server *active_server;

static void stop_signal(int signo) {
    (void)signo;
    if (active_server) active_server->stopping = 1;
}

static int send_all(int fd, const char *data, size_t length) {
    size_t sent = 0;
    while (sent < length) {
#ifdef MSG_NOSIGNAL
        ssize_t n = send(fd, data + sent, length - sent, MSG_NOSIGNAL);
#else
        ssize_t n = send(fd, data + sent, length - sent, 0);
#endif
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static char *find_header_end(char *buffer, size_t length) {
    if (length < 4) return NULL;
    for (size_t i = 0; i + 3 < length; ++i)
        if (memcmp(buffer + i, "\r\n\r\n", 4) == 0) return buffer + i;
    return NULL;
}

static int read_request(int fd, parsed_request *out) {
    char *buffer = malloc(REQUEST_LIMIT);
    if (!buffer) return 500;
    size_t used = 0, header_bytes = 0, body_bytes = 0;
    char *header_end = NULL;
    size_t content_length = 0;
    int have_length = 0;

    while (!header_end) {
        if (used >= HEADER_LIMIT) { free(buffer); return 431; }
        ssize_t n = recv(fd, buffer + used, HEADER_LIMIT - used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(buffer); return 400; }
        used += (size_t)n;
        header_end = find_header_end(buffer, used);
    }
    header_bytes = (size_t)(header_end - buffer) + 4;
    if (header_bytes > HEADER_LIMIT) { free(buffer); return 431; }
    *header_end = '\0';

    char *save = NULL;
    char *line = strtok_r(buffer, "\r\n", &save);
    if (!line) { free(buffer); return 400; }
    char method[16], target[4096], version[16], extra;
    if (sscanf(line, "%15s %4095s %15s %c", method, target, version, &extra) != 3 ||
        (strcmp(version, "HTTP/1.1") != 0 && strcmp(version, "HTTP/1.0") != 0) ||
        strlen(target) >= 2048) {
        free(buffer); return 400;
    }

    while ((line = strtok_r(NULL, "\r\n", &save)) != NULL) {
        char *colon = strchr(line, ':');
        if (!colon || out->header_count >= MZ_HTTP_MAX_HEADERS) {
            free(buffer); return 400;
        }
        *colon++ = '\0';
        while (*colon == ' ' || *colon == '\t') ++colon;
        char *end = colon + strlen(colon);
        while (end > colon && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
        if (!*line) { free(buffer); return 400; }
        for (char *p = line; *p; ++p)
            if (!(isalnum((unsigned char)*p) || *p == '-')) { free(buffer); return 400; }

        if (strcasecmp(line, "Content-Length") == 0) {
            if (have_length) { free(buffer); return 400; }
            char *tail = NULL;
            errno = 0;
            unsigned long long value = strtoull(colon, &tail, 10);
            if (errno || tail == colon || *tail) { free(buffer); return 400; }
            if (value > BODY_LIMIT) { free(buffer); return 413; }
            content_length = (size_t)value;
            have_length = 1;
        }
        if (strcasecmp(line, "Transfer-Encoding") == 0) {
            free(buffer); return 501;
        }
        out->headers[out->header_count].name = line;
        out->headers[out->header_count].value = colon;
        ++out->header_count;
    }

    body_bytes = used - header_bytes;
    if (body_bytes > content_length || (!have_length && body_bytes != 0)) {
        free(buffer); return 400;
    }
    while (body_bytes < content_length) {
        ssize_t n = recv(fd, buffer + header_bytes + body_bytes,
                         content_length - body_bytes, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { free(buffer); return 400; }
        body_bytes += (size_t)n;
    }
    buffer[header_bytes + content_length] = '\0';

    char *first_space = strchr(buffer, ' ');
    if (!first_space) { free(buffer); return 400; }
    *first_space = '\0';
    char *second_space = strchr(first_space + 1, ' ');
    if (!second_space) { free(buffer); return 400; }
    *second_space = '\0';

    out->storage = buffer;
    out->request.method = buffer;
    char *raw_target = first_space + 1;
    char *question = strchr(raw_target, '?');
    if (question) {
        *question++ = '\0';
        out->request.query = question;
    } else out->request.query = "";
    out->request.path = raw_target;
    out->request.body = buffer + header_bytes;
    out->request.body_len = content_length;
    out->request.headers = out->headers;
    out->request.header_count = out->header_count;
    return 0;
}

static int write_response(int fd, mz_http_response *response) {
    const char *body = response->body ? response->body : "";
    size_t body_len = response->body ? response->body_len : 0;
    const char *type = response->content_type ? response->content_type : "text/plain; charset=utf-8";
    if (strchr(type, '\r') || strchr(type, '\n'))
        type = "text/plain; charset=utf-8";
    int status = response->status >= 100 && response->status <= 599 ? response->status : 200;
    const char *reason = status == 200 ? "OK" :
                         status == 201 ? "Created" :
                         status == 204 ? "No Content" :
                         status == 400 ? "Bad Request" :
                         status == 404 ? "Not Found" :
                         status == 413 ? "Payload Too Large" :
                         status == 431 ? "Request Header Fields Too Large" :
                         status == 500 ? "Internal Server Error" :
                         status == 501 ? "Not Implemented" : "Response";
    char header[512];
    int n = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\nX-Content-Type-Options: nosniff\r\n\r\n",
        status, reason, type, body_len);
    if (n < 0 || (size_t)n >= sizeof(header)) return -1;
    if (send_all(fd, header, (size_t)n) != 0) return -1;
    if (status != 204 && body_len) return send_all(fd, body, body_len);
    return 0;
}

mz_http_server *mz_http_server_new(const char *host, unsigned short port) {
    if (!host || strlen(host) >= sizeof(((mz_http_server *)0)->host)) return NULL;
    mz_http_server *server = calloc(1, sizeof(*server));
    if (!server) return NULL;
    strcpy(server->host, host);
    server->port = port;
    server->listen_fd = -1;
    return server;
}

int mz_http_route(mz_http_server *server, const char *method,
                  const char *path, mz_http_handler handler) {
    if (!server || !method || !path || !handler ||
        strlen(method) >= sizeof(server->routes[0].method) ||
        strlen(path) >= sizeof(server->routes[0].path) ||
        server->route_count >= ROUTE_LIMIT) return -1;
    for (size_t i = 0; i < strlen(method); ++i)
        if (!isupper((unsigned char)method[i])) return -1;
    route_entry *route = &server->routes[server->route_count++];
    strcpy(route->method, method);
    strcpy(route->path, path);
    route->handler = handler;
    return 0;
}

int mz_http_set_dynamic_handler(mz_http_server *server,
                                mz_http_handler handler) {
    if (!server) return -1;
    server->dynamic_handler = handler;
    return 0;
}

int mz_http_server_run(mz_http_server *server) {
    if (!server || server->listen_fd >= 0) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(server->port);
    if (inet_pton(AF_INET, server->host, &addr.sin_addr) != 1 ||
        bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 64) != 0) {
        close(fd); return -1;
    }
    server->listen_fd = fd;
    active_server = server;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    while (!server->stopping) {
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof(peer);
        int client = accept(fd, (struct sockaddr *)&peer, &peer_len);
        if (client < 0) {
            if (errno == EINTR) continue;
            if (server->stopping) break;
            continue;
        }
        struct timeval timeout = { IO_TIMEOUT_SECONDS, 0 };
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        parsed_request parsed;
        memset(&parsed, 0, sizeof(parsed));
        {
            char ipbuf[64] = "";
            if (peer.ss_family == AF_INET) {
                struct sockaddr_in *sin = (struct sockaddr_in *)&peer;
                inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf));
            } else if (peer.ss_family == AF_INET6) {
                struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&peer;
                inet_ntop(AF_INET6, &sin6->sin6_addr, ipbuf, sizeof(ipbuf));
            }
            snprintf(parsed.client_ip, sizeof(parsed.client_ip), "%s", ipbuf);
        }
        mz_http_response response = {404, "text/plain; charset=utf-8", "Not Found\n", 10};
        int status = read_request(client, &parsed);
        if (status != 0) {
            response.status = status;
            response.body = status == 413 ? "Payload Too Large\n" :
                            status == 431 ? "Request Headers Too Large\n" :
                            status == 501 ? "Transfer-Encoding not supported\n" :
                            status == 500 ? "Internal Server Error\n" : "Bad Request\n";
            response.body_len = strlen(response.body);
        } else {
            parsed.request.client_ip = parsed.client_ip;
            int matched = 0;
            for (size_t i = 0; i < server->route_count; ++i) {
                route_entry *r = &server->routes[i];
                if (strcmp(r->method, parsed.request.method) == 0 &&
                    strcmp(r->path, parsed.request.path) == 0) {
                    response = (mz_http_response){200, "text/plain; charset=utf-8", "", 0};
                    r->handler(&parsed.request, &response);
                    matched = 1;
                    break;
                }
            }
            if (!matched && server->dynamic_handler) {
                response = (mz_http_response){200, "text/plain; charset=utf-8", "", 0};
                server->dynamic_handler(&parsed.request, &response);
            }
        }
        (void)write_response(client, &response);
        free(parsed.storage);
        close(client);
    }
    active_server = NULL;
    close(fd);
    server->listen_fd = -1;
    return 0;
}

void mz_http_server_stop(mz_http_server *server) {
    if (server) {
        server->stopping = 1;
        if (server->listen_fd >= 0) shutdown(server->listen_fd, SHUT_RDWR);
    }
}

void mz_http_server_free(mz_http_server *server) {
    if (!server) return;
    if (server->listen_fd >= 0) close(server->listen_fd);
    free(server);
}

void mz_http_response_set(mz_http_response *response, int status,
                          const char *content_type, const char *body,
                          size_t body_len) {
    if (!response) return;
    response->status = status;
    response->content_type = content_type;
    response->body = body;
    response->body_len = body_len;
}

void mz_http_response_text(mz_http_response *response, int status,
                           const char *body) {
    if (!body) body = "";
    mz_http_response_set(response, status, "text/plain; charset=utf-8",
                         body, strlen(body));
}

const char *mz_http_request_header(const mz_http_request *request,
                                  const char *name) {
    if (!request || !name) return NULL;
    for (size_t i = 0; i < request->header_count; ++i)
        if (strcasecmp(request->headers[i].name, name) == 0)
            return request->headers[i].value;
    return NULL;
}

unsigned short mz_http_port(const mz_http_server *server) {
    return server ? server->port : 0;
}

size_t mz_http_route_count(const mz_http_server *server) {
    return server ? server->route_count : 0;
}
