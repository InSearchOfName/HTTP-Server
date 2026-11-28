#ifndef RESPONSE_H
#define RESPONSE_H

#include <stddef.h>

char *build_error_response(const char *status_line, const char *body, const char *content_type, size_t *response_len);
char *handle_response(const char *path, size_t *response_len);

#endif
