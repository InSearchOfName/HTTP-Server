#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <string.h>
#include <unistd.h>
#include "server.h"
#include "response.h"

#define CLIENT_TIMEOUT_SEC 5
#define MAX_PATH_LEN 255 // longest request path resolve_filepath accepts
#define MAX_REQUEST_SIZE 16384 // largest incomplete request kept in the buffer

int server_sockfd = -1; // Global to track the socket

static int send_all(int fd, const char *data, size_t total)
{
    size_t sent = 0;

    while (sent < total)
    {
        ssize_t written = write(fd, data + sent, total - sent);

        if (written <= 0)
        {
            perror("write");
            return -1;
        }

        sent += (size_t)written;
    }

    return 0;
}

static int send_error(int fd, const char *status)
{
    char status_line[64];
    char body[64];
    size_t response_len = 0;

    snprintf(status_line, sizeof(status_line), "HTTP/1.1 %s", status);
    snprintf(body, sizeof(body), "<h1>%s</h1>", status);

    char *response = build_error_response(status_line, body, "text/html", &response_len);
    if (!response)
    {
        return -1;
    }

    int result = send_all(fd, response, response_len);
    free(response);
    return result;
}

/* Answers every complete request in buf. Returns -1 when the connection must
 * be closed: after any error response, since the stream can no longer be trusted. */
static int process_buffered_requests(int client_sockfd, Buffer *buf)
{
    ssize_t req_end;

    while ((req_end = buffer_find(buf, "\r\n\r\n", 4)) >= 0)
    {
        char request_line[1024];
        size_t max_copy = sizeof(request_line) - 1;
        size_t copy_len = ((size_t)req_end < max_copy)
                              ? (size_t)req_end
                              : max_copy;

        memcpy(request_line, buf->data, copy_len);
        request_line[copy_len] = '\0';

        /* Only the first line: sscanf would otherwise read a missing field from the next header. */
        char *line_end = strstr(request_line, "\r\n");
        if (line_end)
        {
            *line_end = '\0';
        }

        /* No line end inside the copy: the request line itself is longer than the buffer. */
        if (!line_end && (size_t)req_end > max_copy)
        {
            send_error(client_sockfd, "414 URI Too Long");
            return -1;
        }

        char method[16];
        char path[sizeof(request_line)];
        char version[16];
        char *response;

        if (sscanf(request_line, "%15s %1023s %15s", method, path, version) != 3 ||
            path[0] != '/' || strncmp(version, "HTTP/", 5) != 0)
        {
            send_error(client_sockfd, "400 Bad Request");
            return -1;
        }

        if (strlen(path) > MAX_PATH_LEN)
        {
            send_error(client_sockfd, "414 URI Too Long");
            return -1;
        }

        if (strcmp(version, "HTTP/1.1") != 0 && strcmp(version, "HTTP/1.0") != 0)
        {
            send_error(client_sockfd, "505 HTTP Version Not Supported");
            return -1;
        }

        if (strcmp(method, "GET") != 0)
        {
            send_error(client_sockfd, "501 Not Implemented");
            return -1;
        }

        size_t response_len = 0;

        response = handle_response(path, &response_len);
        if (!response)
        {
            send_error(client_sockfd, "500 Internal Server Error");
            return -1;
        }

        int sent = send_all(client_sockfd, response, response_len);
        free(response);
        buffer_consume(buf, (size_t)req_end + 4);

        if (sent < 0)
        {
            return -1;
        }
    }

    return 0;
}

int start_server(int port)
{
    // Create socket
    server_sockfd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_sockfd < 0)
    {
        perror("Socket creation failed");
        return -1;
    }

    // Allow reusing address immediately after shutdown
    int reuse = 1;
    if (setsockopt(server_sockfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
    {
        perror("setsockopt");
        close(server_sockfd);
        server_sockfd = -1;
        return -1;
    }

    // Configure server address
    struct sockaddr_in server_addr;
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = AF_INET;
    server_addr.sin_addr.s_addr = INADDR_ANY;
    server_addr.sin_port = htons(port);

    // Bind socket to address
    if (bind(server_sockfd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0)
    {
        perror("Bind failed");
        close(server_sockfd);
        server_sockfd = -1;
        return -1;
    }

    // Listen for connections
    if (listen(server_sockfd, 5) < 0)
    {
        perror("Listen failed");
        close(server_sockfd);
        server_sockfd = -1;
        return -1;
    }

    printf("server started on port: %d \n", port);
    return 0;
}

void stop_server()
{
    if (server_sockfd >= 0)
    {
        close(server_sockfd);
        server_sockfd = -1;
        printf("\nServer stopped\n");
    }
}

void accept_client()
{
    struct sockaddr_in client_addr;
    socklen_t client_len = sizeof(client_addr);

    int client_sockfd = accept(server_sockfd, (struct sockaddr *)&client_addr, &client_len);

    if (client_sockfd < 0)
    {
        perror("Failed to accept client\n");
        return;
    }
    /* shortcut: clients are served one at a time, so a silent client would block everyone.
     * A timed-out read()/write() returns -1 and ends the connection; replace with the event loop (#5). */
    struct timeval timeout = {CLIENT_TIMEOUT_SEC, 0};
    if (setsockopt(client_sockfd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        setsockopt(client_sockfd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0)
    {
        perror("setsockopt timeout");
        close(client_sockfd);
        return;
    }

    printf("Client connected!\n");
    handle_client(client_sockfd);
    close(client_sockfd);
}

void handle_client(int client_sockfd)
{
    Buffer buf;
    if (buffer_init(&buf, 4096) != 0)
    {
        fprintf(stderr, "Failed to initialize request buffer\n");
        return;
    }

    char tmp[4096];

    ssize_t n;

    while ((n = read(client_sockfd, tmp, sizeof(tmp))) > 0)
    {
        if (buffer_append(&buf, tmp, (size_t)n) != 0)
        {
            fprintf(stderr, "Failed to append to request buffer\n");
            break;
        }

        if (process_buffered_requests(client_sockfd, &buf) < 0)
        {
            break;
        }

        if (buf.len > MAX_REQUEST_SIZE)
        {
            size_t response_len = 0;
            char *response = build_error_response("HTTP/1.1 431 Request Header Fields Too Large",
                                                  "<h1>431 - Request Header Fields Too Large</h1>",
                                                  "text/html",
                                                  &response_len);
            if (response)
            {
                send_all(client_sockfd, response, response_len);
                free(response);
            }
            break;
        }
    }

    buffer_free(&buf);
}