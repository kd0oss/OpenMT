/*
 * hostlist.h - reads host files with reflectors as they come in: JSON of the DVRef registry, or lines of text
 *
 * The files are large for this board (YSFHosts.json: 450 KB), and most of it is not needed here.  Each piece that arrives
 * is read at once, and only one short line for each reflector is kept:
 *
 *     host <tab> port <tab> number <tab> name <tab> country <newline>
 *
 * number: the talk group (NXDN, P25), the YSF number, or the name of an M17 or D-STAR reflector.
 * For D-STAR the file has lines of "name <tab> address", and the port is 0: it follows from the protocol.
 */
#ifndef HOSTLIST_H
#define HOSTLIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HOSTLIST_HOST       64      /* with the end of the text, as in the settings */
#define HOSTLIST_NAME       49

typedef enum
{
    HOST_NUMBERS,                   /* reflectors with a number and a port */
    HOST_M17,                       /* the number is a name, and the port can be missing */
    HOST_DSTAR                      /* only the lines with REF, XRF, DCS and XLX names are kept, not the repeaters */
} HostKind;

typedef struct
{
    char host[HOSTLIST_HOST];
    char port[8];
    char number[12];
    char name[HOSTLIST_NAME];
    char country[4];
} HostEntry;

typedef struct
{
    /* where the lines go */
    char*        out;
    size_t       size;
    size_t       used;
    unsigned int count;             /* reflectors kept */
    unsigned int skipped;           /* without an IPv4 address or not usable */
    bool         full;              /* the space was too small */
    bool         bad;               /* not the expected format */

    /* the reader */
    bool         json;              /* false: lines of "name host port" */
    HostKind     want;
    bool         remarks;           /* a line with # was seen */
    unsigned int level;             /* depth of the reflectors, 0 = not seen yet */
    bool         closed;            /* the end of the JSON text was seen */
    unsigned int depth;
    uint8_t      kind[8];           /* '{' or '[' of each level */
    bool         inList;            /* inside "reflectors" */
    bool         inText;
    bool         escape;
    unsigned int hexLeft;
    uint32_t     hex;
    uint32_t     high;              /* first half of a character that is written as two */
    bool         isValue;           /* after the colon */
    bool         cut;               /* the text was longer than the space for it */
    bool         comment;
    char         key[16];
    char         text[HOSTLIST_HOST];
    size_t       textLen;
    HostEntry    e;
} HostReader;

void hostReadBegin(HostReader* r, bool json, HostKind kind, char* out, size_t size);
void hostRead(HostReader* r, const char* data, size_t len);

/* true: the file was complete, and at least one reflector was in it.  A D-STAR file may have only remarks. */
bool hostReadEnd(HostReader* r);

#ifdef __cplusplus
}
#endif

#endif
