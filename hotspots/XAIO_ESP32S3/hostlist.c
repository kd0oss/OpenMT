/*
 * hostlist.c - reads the host files of hostfiles.nz0p.com as they come in, see hostlist.h
 */
#include "hostlist.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void hostReadBegin(HostReader* r, bool json, char* out, size_t size)
{
    memset(r, 0x00, sizeof(*r));
    r->json = json;
    r->out = out;
    r->size = size;
}

static void addByte(HostReader* r, char c)
{
    if (r->textLen + 1U < sizeof(r->text))
    {
        r->text[r->textLen++] = c;
    }
    else
    {
        r->cut = true;
    }
}

/* A character as UTF-8 */
static void addChar(HostReader* r, uint32_t c)
{
    if (c < 0x80U)
    {
        addByte(r, (char)c);
    }
    else if (c < 0x800U)
    {
        addByte(r, (char)(0xC0U | (c >> 6)));
        addByte(r, (char)(0x80U | (c & 0x3FU)));
    }
    else if (c < 0x10000U)
    {
        addByte(r, (char)(0xE0U | (c >> 12)));
        addByte(r, (char)(0x80U | ((c >> 6) & 0x3FU)));
        addByte(r, (char)(0x80U | (c & 0x3FU)));
    }
    else
    {
        addByte(r, (char)(0xF0U | (c >> 18)));
        addByte(r, (char)(0x80U | ((c >> 12) & 0x3FU)));
        addByte(r, (char)(0x80U | ((c >> 6) & 0x3FU)));
        addByte(r, (char)(0x80U | (c & 0x3FU)));
    }
}

/* Copies a name: no control characters, one space between words, and not cut inside a character */
static void copyName(char* out, size_t size, const char* in)
{
    size_t n = 0;

    for (; *in != '\0' && n + 1U < size; in++)
    {
        const unsigned char c = (unsigned char)*in;

        if (c <= 0x20U || c == 0x7FU)
        {
            if (n > 0U && out[n - 1U] != ' ')
            {
                out[n++] = ' ';
            }
        }
        else
        {
            out[n++] = (char)c;
        }
    }
    {
        /* the last character: whole, or away */
        size_t start = n;
        size_t need = 1;

        while (start > 0U && ((unsigned char)out[start - 1U] & 0xC0U) == 0x80U)
        {
            start--;
        }
        if (start > 0U)
        {
            const unsigned char c = (unsigned char)out[start - 1U];

            need = c >= 0xF0U ? 4U : (c >= 0xE0U ? 3U : (c >= 0xC0U ? 2U : 1U));
            if (n - start + 1U < need)
            {
                n = start - 1U;
            }
        }
    }
    while (n > 0U && out[n - 1U] == ' ')
    {
        n--;
    }
    out[n] = '\0';
}

static bool hostGood(const char* h)
{
    const size_t n = strlen(h);

    for (const char* c = h; *c != '\0'; c++)
    {
        if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || *c == '.' || *c == '-'))
        {
            return false;
        }
    }
    return n >= 4U && n < HOSTLIST_HOST - 1U;
}

static bool digits(const char* t)
{
    for (; *t != '\0'; t++)
    {
        if (*t < '0' || *t > '9')
        {
            return false;
        }
    }
    return true;
}

static void keep(HostReader* r)
{
    const HostEntry* e = &r->e;
    const long port = strtol(e->port, NULL, 10);
    int n;

    if (!hostGood(e->host) || !digits(e->port) || port < 1L || port > 65535L || !digits(e->number))
    {
        r->skipped++;
        return;
    }
    n = snprintf(r->out + r->used, r->size - r->used, "%s\t%ld\t%s\t%s\t%s\n", e->host, port, e->number, e->name, e->country);
    if (n < 0 || (size_t)n >= r->size - r->used)
    {
        r->full = true;
        return;
    }
    r->used += (size_t)n;
    r->count++;
}

/* ---- "name host port", one in each line */

static void lineEnd(HostReader* r)
{
    if (!r->comment && r->textLen > 0U && !r->cut)
    {
        char name[HOSTLIST_HOST], host[HOSTLIST_HOST], port[8];

        r->text[r->textLen] = '\0';
        if (sscanf(r->text, "%63s %63s %7s", name, host, port) == 3)
        {
            memset(&r->e, 0x00, sizeof(r->e));
            copyName(r->e.name, sizeof(r->e.name), name);
            snprintf(r->e.host, sizeof(r->e.host), "%s", host);
            snprintf(r->e.port, sizeof(r->e.port), "%s", port);
            keep(r);
        }
        else
        {
            r->bad = true;
        }
    }
    else if (r->cut)
    {
        r->skipped++;
    }
    r->textLen = 0U;
    r->comment = false;
    r->cut = false;
}

static void readLines(HostReader* r, char c)
{
    if (c == '\n')
    {
        lineEnd(r);
    }
    else if (c == '#' && r->textLen == 0U)
    {
        r->comment = true;
    }
    else if (!r->comment && c != '\r')
    {
        addByte(r, c);
    }
}

/* ---- JSON: { ..., "reflectors": [ { ... }, { ... } ] } */

/* A value is complete */
static void value(HostReader* r)
{
    HostEntry* e = &r->e;

    r->text[r->textLen] = '\0';
    if (r->inList && r->depth == 3U && r->isValue && (r->textLen > 0U))
    {
        if (strcmp(r->key, "ipv4") == 0 && !r->cut)
        {
            snprintf(e->host, sizeof(e->host), "%s", r->text);
        }
        else if (strcmp(r->key, "port") == 0 && r->textLen < sizeof(e->port))
        {
            memcpy(e->port, r->text, r->textLen + 1U);
        }
        else if (strcmp(r->key, "designator") == 0 && r->textLen < sizeof(e->number))
        {
            memcpy(e->number, r->text, r->textLen + 1U);
        }
        else if (strcmp(r->key, "name") == 0)
        {
            copyName(e->name, sizeof(e->name), r->text);
        }
        else if (strcmp(r->key, "country") == 0)
        {
            copyName(e->country, sizeof(e->country), r->text);
        }
    }
    r->textLen = 0U;
    r->cut = false;
}

static void textByte(HostReader* r, char c)
{
    if (r->hexLeft > 0U)
    {
        const char* const set = "0123456789abcdef";
        const char* at = c == '\0' ? NULL : strchr(set, c >= 'A' && c <= 'F' ? c + 32 : c);

        if (at == NULL)
        {
            r->bad = true;
            return;
        }
        r->hex = (r->hex << 4) | (uint32_t)(at - set);
        if (--r->hexLeft == 0U)
        {
            if (r->hex >= 0xD800U && r->hex < 0xDC00U)
            {
                r->high = r->hex;
            }
            else if (r->hex >= 0xDC00U && r->hex < 0xE000U)
            {
                if (r->high != 0U)
                {
                    addChar(r, 0x10000U + ((r->high - 0xD800U) << 10) + (r->hex - 0xDC00U));
                }
                r->high = 0U;
            }
            else
            {
                addChar(r, r->hex == 0U ? ' ' : r->hex);
            }
        }
    }
    else if (r->escape)
    {
        r->escape = false;
        if (c == 'u')
        {
            r->hexLeft = 4U;
            r->hex = 0U;
        }
        else
        {
            addByte(r, c == 'n' || c == 't' || c == 'r' || c == 'b' || c == 'f' ? ' ' : c);
        }
    }
    else if (c == '\\')
    {
        r->escape = true;
    }
    else if (c == '"')
    {
        r->inText = false;
        if (!r->isValue)
        {
            r->text[r->textLen] = '\0';
            snprintf(r->key, sizeof(r->key), "%.15s", r->cut || r->textLen > 15U ? "" : r->text);
            r->textLen = 0U;
            r->cut = false;
        }
    }
    else
    {
        addByte(r, c == '\0' ? ' ' : c);
    }
}

static void readJson(HostReader* r, char c)
{
    if (r->inText)
    {
        textByte(r, c);
        return;
    }
    switch (c)
    {
        case '"':
            r->inText = true;
            r->textLen = 0U;
            r->cut = false;
            r->high = 0U;
            if (r->depth > 0U && r->kind[r->depth - 1U] == '[')
            {
                r->isValue = true;
            }
            break;
        case ':':
            r->isValue = true;
            break;
        case '{':
        case '[':
            if (r->closed || r->depth >= sizeof(r->kind) || (r->depth == 0U && c != '{'))
            {
                r->bad = true;
                return;
            }
            if (c == '[' && r->depth == 1U)
            {
                r->inList = strcmp(r->key, "reflectors") == 0;
            }
            r->kind[r->depth++] = (uint8_t)c;
            if (r->inList && r->depth == 3U)
            {
                memset(&r->e, 0x00, sizeof(r->e));
            }
            r->isValue = false;
            break;
        case '}':
        case ']':
            if (r->depth == 0U || r->kind[r->depth - 1U] != (c == '}' ? '{' : '['))
            {
                r->bad = true;
                return;
            }
            value(r);
            if (r->inList && r->depth == 3U)
            {
                keep(r);
            }
            r->depth--;
            r->isValue = false;
            if (r->depth == 1U)
            {
                r->inList = false;
            }
            r->closed = r->depth == 0U;
            break;
        case ',':
            value(r);
            r->isValue = false;
            break;
        case ' ':
        case '\t':
        case '\r':
        case '\n':
            break;
        default:
            if (r->depth == 0U)
            {
                r->bad = true;              /* a web page, or an error message */
            }
            else if (r->isValue && c != 'n' && c != 'u' && c != 'l')        /* null = no value */
            {
                addByte(r, c);
            }
            break;
    }
}

void hostRead(HostReader* r, const char* data, size_t len)
{
    for (size_t i = 0; i < len && !r->bad && !r->full; i++)
    {
        if (r->json)
        {
            readJson(r, data[i]);
        }
        else
        {
            readLines(r, data[i]);
        }
    }
}

bool hostReadEnd(HostReader* r)
{
    if (!r->json)
    {
        lineEnd(r);
    }
    return !r->bad && !r->full && r->count > 0U && (!r->json || r->closed);
}
