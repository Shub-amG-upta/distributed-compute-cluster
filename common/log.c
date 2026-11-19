#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "util.h"

static char    g_component[32] = "LOG";
static int32_t g_worker_id     = -1;

void log_set_component(const char *tag)
{
    strlcpy_osn(g_component, tag, sizeof g_component);
}

void log_set_worker_id(int32_t id)
{
    g_worker_id = id;
}

/* Build the whole line in one buffer and write it with ONE fputs + fflush, so lines
 * from different parts of the program never interleave mid-line. */
static void emit(const char *tag, const char *fmt, va_list ap)
{
    char hms[9];
    char line[4096];
    wall_hms(hms);

    /* Reserve 1 byte for the '\n' we append at the end. */
    size_t room = sizeof line - 1;
    int n = snprintf(line, room, "[%s] [%s] ", hms, tag);
    if (n < 0 || (size_t)n >= room)
        return;
    vsnprintf(line + n, room - (size_t)n, fmt, ap);   /* truncates long messages safely */

    size_t len = strlen(line);
    line[len] = '\n';
    line[len + 1] = '\0';
    fputs(line, stdout);
    fflush(stdout);
}

void log_line(const char *fmt, ...)
{
    char tag[64];
    if (strcmp(g_component, "WORKER") == 0 && g_worker_id >= 0)
        snprintf(tag, sizeof tag, "WORKER %d", (int)g_worker_id);
    else
        strlcpy_osn(tag, g_component, sizeof tag);

    va_list ap;
    va_start(ap, fmt);
    emit(tag, fmt, ap);
    va_end(ap);
}

void log_tag(const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    emit(tag, fmt, ap);
    va_end(ap);
}
