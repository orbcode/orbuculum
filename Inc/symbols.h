/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Symbol Management
 * =================
 *
 * Files, functions and lines by number, for the tools that count things against them. This sits on top of
 * the ELF loader (loadelf), which is where everything comes from.
 */

#ifndef _SYMBOLS_H_
#define _SYMBOLS_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASSY_NOT_FOUND    0xffffffff        /* Assembly line not found */
#define NO_LINE           0xffffffff        /* No line number defined */
#define NO_FILE           0xffffffff        /* No file defined */
#define NO_FUNCTION       0xffffffff        /* No function defined */
#define NO_DESTADDRESS    0xffffffe0        /* No address defined */

#define SPECIALS_MASK     0xffffff80
#define FN_SLEEPING       (SPECIALS_MASK|0xfb)        /* Marker for sleeping case */
#define FN_SLEEPING_STR   "** Sleeping **"            /* String for sleeping case */

#define INTERRUPT         (SPECIALS_MASK|0xfd)
#define FN_INTERRUPT_STR  "INTERRUPT"

enum symbolErr { SYMBOL_OK, SYMBOL_NOELF, SYMBOL_UNSPECIFIED };

/* What is known about one instruction */
struct assyLineEntry

{
    uint32_t addr;                          /* Address of this assembly */
    uint32_t codes;                         /* Binary code for the line */
    bool is4Byte;                           /* Indicate if this is a 4 byte entry */
    bool isJump;                            /* This is a potential jump */
    bool isSubCall;                         /* this is a subrouine call (BL/BLX) */
    bool isReturn;                          /* this is a return instruction (i.e. branch to LR or pop into PC) */
    uint32_t jumpdest;                      /* If this is an absolute jump, the destination */
};

/* The full set of symbols. Only the counts are for looking at from outside. */
struct SymbolSet
{
    uint32_t sourceCount;                  /* Number of source lines we have loaded */
    uint32_t fileCount;                    /* Number of files we have loaded */
    uint32_t functionCount;                /* Number of functions we have loaded */

    void *priv;                            /* The rest of it */
};

/* An entry in the names table ... what we return to our caller */
struct nameEntry
{
    uint32_t fileindex;                    /* Index of filename */
    uint32_t functionindex;                /* Index of functionname */
    uint32_t line;                         /* Source line containing the address */
    const struct assyLineEntry *assy;      /* The instruction at the address, if those are being recorded */
    uint32_t assyLine;                     /* Index of it in assy, or ASSY_NOT_FOUND if there is no code there */
    uint32_t addr;                         /* Matched address */
};

// ====================================================================================================
enum symbolErr SymbolSetCreate( struct SymbolSet **ss, const char *filename, const char *deleteMaterial,
                                bool demanglecpp, bool recordAssy );
void SymbolSetDelete( struct SymbolSet **s );
bool SymbolSetValid( struct SymbolSet **s, char *filename );
const char *SymbolFilename( struct SymbolSet *s, uint32_t index );
const char *SymbolFunction( struct SymbolSet *s, uint32_t index );
bool SymbolLookup( struct SymbolSet *s, uint32_t addr, struct nameEntry *n );
bool SymbolCanDemangle( void );
// ====================================================================================================

#ifdef __cplusplus
}
#endif

#endif
