#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/epoll.h>
#include <assert.h>
#include <string.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <time.h>

#define RMAX 4096
#define HMAX 1024
#define BMAX 65536      // increased for directory listing HTML
#define MAXEVENTS 100
#define CHUNK_SIZE 4096 // increased chunk size for better throughput

static char saved_data[1025];
static int saved_size = 6;
static const char default_data[] = "(NULL)";

struct client {
    int fd;
    int filefd;
    off_t file_size;
    off_t file_offset;
    char request_buf[RMAX+1];
    int req_len;
    char response_header[HMAX];
    int HSIZE;
    char response_body[BMAX];
    int BSIZE;
};

// ─── MIME types ───────────────────────────────────────────────────────────────

static const char* get_mime_type(const char* filename) {
    const char* ext = strrchr(filename, '.');
    if (!ext) return "application/octet-stream";
    if (strcmp(ext, ".html") == 0 || strcmp(ext, ".htm") == 0) return "text/html";
    if (strcmp(ext, ".css")  == 0) return "text/css";
    if (strcmp(ext, ".js")   == 0) return "application/javascript";
    if (strcmp(ext, ".json") == 0) return "application/json";
    if (strcmp(ext, ".png")  == 0) return "image/png";
    if (strcmp(ext, ".jpg")  == 0 || strcmp(ext, ".jpeg") == 0) return "image/jpeg";
    if (strcmp(ext, ".gif")  == 0) return "image/gif";
    if (strcmp(ext, ".svg")  == 0) return "image/svg+xml";
    if (strcmp(ext, ".txt")  == 0) return "text/plain";
    if (strcmp(ext, ".pdf")  == 0) return "application/pdf";
    return "application/octet-stream";
}

// ─── Directory listing ────────────────────────────────────────────────────────

static int build_directory_listing(const char* path, const char* url_path, char* out, int maxlen) {
    DIR* dir = opendir(path);
    if (!dir) return -1;

    int len = 0;
    len += snprintf(out + len, maxlen - len,
        "<!DOCTYPE html><html><head>"
        "<meta charset=\"UTF-8\">"
        "<title>Index of %s</title>"
        "<style>"
        "body { font-family: monospace; max-width: 800px; margin: 40px auto; padding: 0 20px; background: #0d1117; color: #c9d1d9; }"
        "h1 { color: #58a6ff; border-bottom: 1px solid #30363d; padding-bottom: 10px; }"
        "table { width: 100%%; border-collapse: collapse; }"
        "tr:hover { background: #161b22; }"
        "td, th { padding: 8px 12px; text-align: left; border-bottom: 1px solid #21262d; }"
        "th { color: #8b949e; font-size: 12px; text-transform: uppercase; }"
        "a { color: #58a6ff; text-decoration: none; }"
        "a:hover { text-decoration: underline; }"
        ".size { color: #8b949e; }"
        ".dir { color: #f0883e; }"
        "</style>"
        "</head><body>"
        "<h1>Index of %s</h1>"
        "<table>"
        "<tr><th>Name</th><th>Size</th><th>Modified</th></tr>",
        url_path, url_path);

    // parent directory link
    if (strcmp(url_path, "/") != 0) {
        len += snprintf(out + len, maxlen - len,
            "<tr><td><a href=\"../\">../</a></td><td class=\"size\">-</td><td>-</td></tr>");
    }

    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue; // skip hidden files

        char full_path[768];
        snprintf(full_path, sizeof(full_path), "%s/%s", path, entry->d_name);

        struct stat st;
        if (stat(full_path, &st) < 0) continue;

        // format size
        char size_str[32];
        if (S_ISDIR(st.st_mode)) {
            snprintf(size_str, sizeof(size_str), "-");
        } else if (st.st_size < 1024) {
            snprintf(size_str, sizeof(size_str), "%ld B", (long)st.st_size);
        } else if (st.st_size < 1024 * 1024) {
            snprintf(size_str, sizeof(size_str), "%.1f KB", st.st_size / 1024.0);
        } else {
            snprintf(size_str, sizeof(size_str), "%.1f MB", st.st_size / (1024.0 * 1024.0));
        }

        // format modified time
        char time_str[64];
        struct tm* tm_info = localtime(&st.st_mtime);
        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M", tm_info);

        if (S_ISDIR(st.st_mode)) {
            len += snprintf(out + len, maxlen - len,
                "<tr>"
                "<td><a href=\"%s/\" class=\"dir\">%s/</a></td>"
                "<td class=\"size\">%s</td>"
                "<td class=\"size\">%s</td>"
                "</tr>",
                entry->d_name, entry->d_name, size_str, time_str);
        } else {
            len += snprintf(out + len, maxlen - len,
                "<tr>"
                "<td><a href=\"%s\">%s</a></td>"
                "<td class=\"size\">%s</td>"
                "<td class=\"size\">%s</td>"
                "</tr>",
                entry->d_name, entry->d_name, size_str, time_str);
        }

        if (len >= maxlen - 512) break; // safety margin
    }

    closedir(dir);

    len += snprintf(out + len, maxlen - len,
        "</table>"
        "<p style=\"color:#8b949e;font-size:12px;margin-top:20px;\">fast-http / epoll</p>"
        "</body></html>");

    return len;
}

// ─── Send helpers ─────────────────────────────────────────────────────────────

static void send_data(int clientfd, const char* buf, int size) {
    int total = 0;
    while (total < size) {
        int rc = send(clientfd, buf + total, size - total, 0);
        if (rc <= 0) break;
        total += rc;
    }
}

// ─── Parse request and prepare response ──────────────────────────────────────

static void parse_and_prepare(struct client* c) {
    c->response_header[0] = '\0';
    c->HSIZE = 0;
    c->response_body[0] = '\0';
    c->BSIZE = 0;

    char* request = c->request_buf;
    char* end_of_headers = strstr(request, "\r\n\r\n");
    if (!end_of_headers) {
        c->HSIZE = sprintf(c->response_header, "HTTP/1.1 400 Bad Request\r\n\r\n");
        return;
    }

    char* end_of_reqline = strstr(request, "\r\n");
    if (!end_of_reqline) {
        c->HSIZE = sprintf(c->response_header, "HTTP/1.1 400 Bad Request\r\n\r\n");
        return;
    }
    *end_of_reqline = '\0';

    // ── GET /hello ──
    if (strncmp(request, "GET /hello HTTP/1.1", 19) == 0) {
        strcpy(c->response_body, "greetings");
        c->BSIZE = 9;
        c->HSIZE = sprintf(c->response_header,
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 9\r\n\r\n");
    }
    // ── GET /headers ──
    else if (strncmp(request, "GET /headers HTTP/1.1", 21) == 0) {
        char* headers_start = end_of_reqline + 2;
        int raw_len = (int)(end_of_headers - headers_start);
        if (raw_len > BMAX) {
            c->HSIZE = sprintf(c->response_header, "HTTP/1.1 413 Request Entity Too Large\r\n\r\n");
            return;
        }
        memcpy(c->response_body, headers_start, raw_len);
        c->BSIZE = raw_len;
        c->HSIZE = sprintf(c->response_header,
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n", c->BSIZE);
    }
    // ── GET /stored ──
    else if (strncmp(request, "GET /stored HTTP/1.1", 20) == 0) {
        memcpy(c->response_body, saved_data, saved_size);
        c->BSIZE = saved_size;
        c->HSIZE = sprintf(c->response_header,
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n", c->BSIZE);
    }
    // ── POST /data ──
    else if (strncmp(request, "POST /data HTTP/1.1", 19) == 0) {
        char* headers_start = end_of_reqline + 2;
        char* cl = strstr(headers_start, "Content-Length:");
        int content_len = 0;
        if (cl) sscanf(cl + 15, "%d", &content_len);

        if (content_len > 1024) {
            c->HSIZE = sprintf(c->response_header, "HTTP/1.1 413 Request Entity Too Large\r\n\r\n");
            return;
        }

        char* body_start = end_of_headers + 4;
        int body_len = c->req_len - (int)(body_start - request);
        int copy_len = (body_len >= content_len) ? content_len : body_len;

        memcpy(c->response_body, body_start, copy_len);
        c->BSIZE = copy_len;
        memcpy(saved_data, c->response_body, c->BSIZE);
        saved_size = c->BSIZE;
        c->HSIZE = sprintf(c->response_header,
            "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %d\r\n\r\n", c->BSIZE);
    }
    // ── GET /path (file or directory) ──
    else if (strncmp(request, "GET /", 5) == 0 && strstr(request, " HTTP/1.1") != NULL) {
        // extract path between "GET /" and " HTTP/1.1"
        char* path_start = request + 5;
        char* path_end   = strstr(path_start, " HTTP/1.1");
        char url_path[256];
        url_path[0] = '\0';
        if (path_end && path_end > path_start) {
            int plen = (int)(path_end - path_start);
            if (plen > 255) plen = 255;
            memcpy(url_path, path_start, plen);
            url_path[plen] = '\0';
        }

        // build filesystem path
        char filepath[512];
        if (url_path[0] == '\0') {
            snprintf(filepath, sizeof(filepath), ".");
        } else {
            snprintf(filepath, sizeof(filepath), "%s", url_path);
        }

        struct stat st;
        if (stat(filepath, &st) < 0) {
            c->HSIZE = sprintf(c->response_header, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
            return;
        }

        // ── Directory ──
        if (S_ISDIR(st.st_mode)) {
            char display_path[260];
            snprintf(display_path, sizeof(display_path), "/%s", url_path);

            int blen = build_directory_listing(filepath, display_path, c->response_body, BMAX);
            if (blen < 0) {
                c->HSIZE = sprintf(c->response_header, "HTTP/1.1 500 Internal Server Error\r\n\r\n");
                return;
            }
            c->BSIZE = blen;
            c->HSIZE = sprintf(c->response_header,
                "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: %d\r\n\r\n", c->BSIZE);
        }
        // ── Regular file ──
        else if (S_ISREG(st.st_mode)) {
            int fd = open(filepath, O_RDONLY);
            if (fd < 0) {
                c->HSIZE = sprintf(c->response_header, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
                return;
            }
            c->filefd = fd;
            c->file_size = st.st_size;
            c->file_offset = 0;
            const char* mime = get_mime_type(filepath);
            c->HSIZE = sprintf(c->response_header,
                "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\n\r\n",
                mime, (long)st.st_size);
        }
        else {
            c->HSIZE = sprintf(c->response_header, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
        }
    }
    else {
        c->HSIZE = sprintf(c->response_header, "HTTP/1.1 400 Bad Request\r\n\r\n");
    }
}

// ─── Chunked file sender ──────────────────────────────────────────────────────

static int send_chunk_of_file(struct client* c) {
    if (c->HSIZE > 0) {
        int rc = send(c->fd, c->response_header, c->HSIZE, 0);
        if (rc < 0) return -1;
        if (rc < c->HSIZE) {
            memmove(c->response_header, c->response_header + rc, c->HSIZE - rc);
            c->HSIZE -= rc;
            return 0;
        }
        c->HSIZE = 0;
    }

    if (c->filefd < 0) return 1;

    char chunk[CHUNK_SIZE];
    ssize_t remain = c->file_size - c->file_offset;
    if (remain <= 0) {
        close(c->filefd);
        c->filefd = -1;
        return 1;
    }

    ssize_t to_read = (remain < CHUNK_SIZE) ? remain : CHUNK_SIZE;
    ssize_t rd = read(c->filefd, chunk, to_read);
    if (rd < 0) return -1;

    ssize_t sent = send(c->fd, chunk, rd, 0);
    if (sent < 0) return -1;
    if (sent < rd) {
        lseek(c->filefd, (off_t)(sent - rd), SEEK_CUR);
        return 0;
    }

    c->file_offset += rd;
    if (c->file_offset >= c->file_size) {
        close(c->filefd);
        c->filefd = -1;
        return 1;
    }
    return 0;
}

static int send_any_response(struct client* c) {
    if (c->HSIZE > 0 && c->BSIZE > 0 && c->filefd < 0) {
        send_data(c->fd, c->response_header, c->HSIZE);
        send_data(c->fd, c->response_body, c->BSIZE);
        return 1;
    } else if (c->HSIZE > 0 && c->BSIZE == 0 && c->filefd < 0) {
        send_data(c->fd, c->response_header, c->HSIZE);
        return 1;
    } else if (c->filefd >= 0) {
        int result = send_chunk_of_file(c);
        if (result < 0) return -1;
        return result;
    }
    return 1;
}

// ─── Main ─────────────────────────────────────────────────────────────────────

int main(int argc, char* argv[]) {
    assert(argc == 2);
    int port = atoi(argv[1]);
    memcpy(saved_data, default_data, saved_size);

    int listenfd = socket(AF_INET, SOCK_STREAM, 0);
    assert(listenfd >= 0);

    int optval = 1;
    setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval));

    struct sockaddr_in serveraddr;
    memset(&serveraddr, 0, sizeof(serveraddr));
    serveraddr.sin_family      = AF_INET;
    serveraddr.sin_addr.s_addr = htonl(INADDR_ANY);
    serveraddr.sin_port        = htons(port);

    assert(bind(listenfd, (struct sockaddr*)&serveraddr, sizeof(serveraddr)) == 0);
    assert(listen(listenfd, 128) == 0); // increased backlog

    int epollfd = epoll_create1(0);
    assert(epollfd >= 0);

    static struct client* clients[10000];
    memset(clients, 0, sizeof(clients));

    struct epoll_event ev;
    ev.events  = EPOLLIN;
    ev.data.fd = listenfd;
    epoll_ctl(epollfd, EPOLL_CTL_ADD, listenfd, &ev);

    struct epoll_event events[MAXEVENTS];

    printf("fast-http listening on port %d\n", port);
    printf("Serving files from: %s\n", getcwd(NULL, 0));

    while (1) {
        int nready = epoll_wait(epollfd, events, MAXEVENTS, -1);
        if (nready < 0) {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < nready; i++) {
            int sock = events[i].data.fd;
            uint32_t epevents = events[i].events;

            if (sock == listenfd) {
                struct sockaddr_in caddr;
                socklen_t clen = sizeof(caddr);
                int clientfd = accept(listenfd, (struct sockaddr*)&caddr, &clen);
                if (clientfd < 0) continue;

                fcntl(clientfd, F_SETFL, O_NONBLOCK);

                struct client* c = calloc(1, sizeof(struct client));
                c->fd    = clientfd;
                c->filefd = -1;
                clients[clientfd] = c;

                struct epoll_event ev2;
                ev2.events  = EPOLLIN;
                ev2.data.fd = clientfd;
                epoll_ctl(epollfd, EPOLL_CTL_ADD, clientfd, &ev2);
            }
            else {
                struct client* c = clients[sock];
                if (!c) continue;

                if (epevents & (EPOLLERR | EPOLLHUP)) {
                    goto cleanup;
                }

                if (epevents & EPOLLIN) {
                    int space = RMAX - c->req_len;
                    if (space <= 0) goto cleanup;

                    int r = recv(c->fd, c->request_buf + c->req_len, space, 0);
                    if (r <= 0) goto cleanup;

                    c->req_len += r;
                    c->request_buf[c->req_len] = '\0';

                    if (strstr(c->request_buf, "\r\n\r\n")) {
                        parse_and_prepare(c);
                        struct epoll_event ev3;
                        ev3.events  = EPOLLOUT;
                        ev3.data.fd = sock;
                        epoll_ctl(epollfd, EPOLL_CTL_MOD, sock, &ev3);
                    }
                }
                else if (epevents & EPOLLOUT) {
                    int rc = send_any_response(c);
                    if (rc < 0 || rc == 1) goto cleanup;
                }
                continue;

            cleanup:
                epoll_ctl(epollfd, EPOLL_CTL_DEL, c->fd, NULL);
                close(c->fd);
                if (c->filefd >= 0) close(c->filefd);
                free(c);
                clients[sock] = NULL;
            }
        }
    }

    close(listenfd);
    close(epollfd);
    return 0;
}
