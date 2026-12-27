#include "http.h"

#include <string.h>

void zh_http_text(struct zh_http_response *reply, unsigned status, const char *text)
{
    reply->status = status;
    reply->content_type = "application/json";
    reply->body = strdup(text);
    if (reply->body)
        reply->size = strlen(reply->body);
    else
        reply->status = 500;
}
