/* Minimal Win32 implementation of the linenoise API used by eugraph-shell.
 *
 * The vendored linenoise.c is POSIX/termios-only. Windows keeps the original
 * file untouched for Linux/macOS builds and links this portable fallback for
 * MSVC: plain fgets-based input, in-memory history, and the completion/hints
 * callbacks kept for API compatibility (rich line editing is not required).
 */
#include "linenoise.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char* linenoiseEditMore = (char*)1;

static linenoiseCompletionCallback* completionCallback = NULL;
static linenoiseHintsCallback* hintsCallback = NULL;
static linenoiseFreeHintsCallback* freeHintsCallback = NULL;

static char** history = NULL;
static int history_len = 0;
static int history_max_len = 100;

static char* dupString(const char* s) {
    if (s == NULL)
        s = "";
    size_t n = strlen(s) + 1;
    char* copy = (char*)malloc(n);
    if (copy != NULL)
        memcpy(copy, s, n);
    return copy;
}

void linenoiseSetCompletionCallback(linenoiseCompletionCallback* fn) {
    completionCallback = fn;
}

void linenoiseSetHintsCallback(linenoiseHintsCallback* fn) {
    hintsCallback = fn;
}

void linenoiseSetFreeHintsCallback(linenoiseFreeHintsCallback* fn) {
    freeHintsCallback = fn;
}

void linenoiseAddCompletion(linenoiseCompletions* lc, const char* str) {
    if (lc == NULL || str == NULL)
        return;
    char** cvec = (char**)realloc(lc->cvec, sizeof(char*) * (lc->len + 1));
    if (cvec == NULL)
        return;
    lc->cvec = cvec;
    lc->cvec[lc->len] = dupString(str);
    if (lc->cvec[lc->len] != NULL)
        lc->len++;
}

char* linenoise(const char* prompt) {
    if (prompt != NULL) {
        fputs(prompt, stdout);
        fflush(stdout);
    }

    static const size_t initial_capacity = 256;
    size_t capacity = initial_capacity;
    char* line = (char*)malloc(capacity);
    if (line == NULL)
        return NULL;
    size_t length = 0;

    int c = EOF;
    while ((c = fgetc(stdin)) != EOF && c != '\n') {
        if (length + 2 > capacity) {
            capacity *= 2;
            char* grown = (char*)realloc(line, capacity);
            if (grown == NULL) {
                free(line);
                return NULL;
            }
            line = grown;
        }
        line[length++] = (char)c;
    }
    if (c == EOF && length == 0) {
        free(line);
        return NULL;
    }
    if (length > 0 && line[length - 1] == '\r')
        length--;
    line[length] = '\0';
    return line;
}

void linenoiseFree(void* ptr) {
    free(ptr);
}

int linenoiseHistoryAdd(const char* line) {
    if (line == NULL || history_max_len <= 0)
        return 0;
    if (history_len > 0 && strcmp(history[history_len - 1], line) == 0)
        return 1;
    if (history_len == history_max_len) {
        free(history[0]);
        memmove(history, history + 1, sizeof(char*) * (size_t)(history_max_len - 1));
        history_len--;
    }
    char** grown = (char**)realloc(history, sizeof(char*) * (size_t)(history_len + 1));
    if (grown == NULL)
        return 0;
    history = grown;
    history[history_len] = dupString(line);
    if (history[history_len] == NULL)
        return 0;
    history_len++;
    return 1;
}

int linenoiseHistorySetMaxLen(int len) {
    if (len < 1)
        return 0;
    if (len < history_max_len && history != NULL) {
        for (int i = len; i < history_len; ++i)
            free(history[i]);
        if (history_len > len)
            history_len = len;
        char** shrunk = (char**)realloc(history, sizeof(char*) * (size_t)len);
        if (shrunk != NULL)
            history = shrunk;
    }
    history_max_len = len;
    return 1;
}

int linenoiseHistorySave(const char* filename) {
    FILE* fp = fopen(filename, "w");
    if (fp == NULL)
        return -1;
    for (int i = 0; i < history_len; ++i) {
        if (fputs(history[i], fp) == EOF || fputc('\n', fp) == EOF) {
            fclose(fp);
            return -1;
        }
    }
    return fclose(fp) == 0 ? 0 : -1;
}

int linenoiseHistoryLoad(const char* filename) {
    FILE* fp = fopen(filename, "r");
    if (fp == NULL)
        return -1;
    char buf[4096];
    while (fgets(buf, sizeof(buf), fp) != NULL) {
        size_t len = strlen(buf);
        while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
            buf[--len] = '\0';
        if (len > 0)
            linenoiseHistoryAdd(buf);
    }
    fclose(fp);
    return 0;
}

void linenoiseClearScreen(void) {
    fputs("\x1b[H\x1b[2J", stdout);
    fflush(stdout);
}

void linenoiseSetMultiLine(int ml) {
    (void)ml;
}

void linenoisePrintKeyCodes(void) {
    (void)completionCallback;
    (void)hintsCallback;
    (void)freeHintsCallback;
}

void linenoiseMaskModeEnable(void) {
}

void linenoiseMaskModeDisable(void) {
}

int linenoiseEditStart(struct linenoiseState* l, int stdin_fd, int stdout_fd, char* buf, size_t buflen,
                       const char* prompt) {
    (void)stdin_fd;
    (void)stdout_fd;
    if (l == NULL || buf == NULL || buflen == 0)
        return -1;
    if (prompt != NULL)
        fputs(prompt, stdout);
    fflush(stdout);
    if (fgets(buf, (int)buflen, stdin) == NULL)
        return -1;
    buf[strcspn(buf, "\r\n")] = '\0';
    if (l != NULL) {
        l->buf = buf;
        l->buflen = buflen;
        l->len = strlen(buf);
        l->pos = l->len;
    }
    return 0;
}

char* linenoiseEditFeed(struct linenoiseState* l) {
    (void)l;
    return NULL;
}

void linenoiseEditStop(struct linenoiseState* l) {
    (void)l;
}

void linenoiseHide(struct linenoiseState* l) {
    (void)l;
}

void linenoiseShow(struct linenoiseState* l) {
    (void)l;
}
