/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Symbol Management
 * =================
 *
 * Files, functions and lines by number, for the tools that count things against them (orbtop, orbstat and
 * orbprofile). Everything comes from the ELF loader. What is added here is;
 *
 *   Numbers. Every file and every function has an index, and things that have the same name have the same
 *   index. Index zero of each is for when there is no name to be had.
 *
 *   Functions as a disassembly listing has them. Everything from one label in the code to the next goes by
 *   the name of that label, whether or not it is a function. (This module used to work by reading a listing
 *   from objdump, and the tools report what they always did.)
 *
 *   What kind of instruction is at an address, for following the flow of a program; whether it is a call, a
 *   return or a jump, and where a jump goes to if that can be worked out.
 */

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <assert.h>
#include "uthash.h"
#include "generics.h"
#include "loadelf.h"

/* The loader has its own idea of these, for its own purposes. The ones that the tools know about are wanted here. */
#undef NO_LINE
#undef NO_FILE
#undef NO_DESTADDRESS

#include "symbols.h"

#define NO_FUNCTION_TXT "No Function Name"
#define NO_FILE_TXT     "No Source"

struct nameIndex                           /* A name of a file or a function, and the number that it goes by */
{
    char *name;
    uint32_t index;

    UT_hash_handle hh;
};

struct nameTable                           /* Names in the order that they were met, and a way to find one quickly */
{
    struct nameIndex *byName;
    const char **names;
    uint32_t count;
};

struct assyIndex                           /* An instruction that has been looked at already */
{
    uint32_t addr;
    struct assyLineEntry a;

    UT_hash_handle hh;
};

struct symbolSetPriv
{
    struct symbol *p;                      /* What the loader made of the file */
    struct nameTable files;                /* Names of the files in it, and their indices */
    struct nameTable functions;            /* ...and the same for the functions */
    bool recordAssy;                       /* Instructions are wanted */
    struct assyIndex *assy;                /* Those that have been asked about so far */
};

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Internal routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
static uint32_t _nameIndex( struct nameTable *t, const char *name, bool add )

/* Get the index that a name goes by, giving it the next one if it has not been met before and that is wanted */

{
    struct nameIndex *n;

    HASH_FIND_STR( t->byName, name, n );

    if ( ( !n ) && ( add ) )
    {
        n = ( struct nameIndex * )calloc( 1, sizeof( struct nameIndex ) );
        MEMCHECK( n, 0 );
        n->name = strdup( name );
        MEMCHECK( n->name, 0 );
        n->index = t->count++;
        t->names = ( const char ** )realloc( t->names, sizeof( char * ) * t->count );
        MEMCHECK( t->names, 0 );
        t->names[n->index] = n->name;
        HASH_ADD_KEYPTR( hh, t->byName, n->name, strlen( n->name ), n );
    }

    return n ? n->index : 0;
}
// ====================================================================================================
static void _flushNames( struct nameTable *t )

{
    struct nameIndex *n, *tmp;

    HASH_ITER( hh, t->byName, n, tmp )
    {
        HASH_DEL( t->byName, n );
        free( n->name );
        free( n );
    }

    free( t->names );
    memset( t, 0, sizeof( struct nameTable ) );
}
// ====================================================================================================
static uint32_t _signExtend( uint32_t v, unsigned int bits )

{
    return ( v & ( 1u << ( bits - 1 ) ) ) ? ( v | ~( ( 1u << bits ) - 1 ) ) : v;
}
// ====================================================================================================
static uint32_t _branchDest( uint32_t addr, uint32_t codes, bool is4Byte )

/* Work out where a branch with its destination in the instruction goes to, or NO_DESTADDRESS if this is not one */

{
    const uint32_t pc = addr + 4;

    if ( !is4Byte )
    {
        if ( ( codes & 0xf000 ) == 0xd000 )
        {
            /* Conditional branch (T1). Conditions 14 and 15 are udf and svc, which do not go anywhere that is known here */
            return ( ( codes & 0x0e00 ) == 0x0e00 ) ? NO_DESTADDRESS : pc + _signExtend( ( codes & 0xff ) << 1, 9 );
        }

        if ( ( codes & 0xf800 ) == 0xe000 )
        {
            /* Unconditional branch (T2) */
            return pc + _signExtend( ( codes & 0x7ff ) << 1, 12 );
        }

        if ( ( codes & 0xf500 ) == 0xb100 )
        {
            /* Compare and branch on zero or not zero, which only goes forwards */
            return pc + ( ( ( codes >> 3 ) & 0x40 ) | ( ( codes >> 2 ) & 0x3e ) );
        }

        return NO_DESTADDRESS;
    }

    const uint32_t hw1 = codes >> 16;
    const uint32_t hw2 = codes & 0xffff;
    const uint32_t s = ( hw1 >> 10 ) & 1;
    const uint32_t j1 = ( hw2 >> 13 ) & 1;
    const uint32_t j2 = ( hw2 >> 11 ) & 1;

    if ( ( hw1 & 0xf800 ) != 0xf000 )
    {
        return NO_DESTADDRESS;
    }

    if ( ( hw2 & 0xd000 ) == 0x8000 )
    {
        /* Conditional branch (T3), unless the condition is one of those that mark out the system instructions */
        if ( ( hw1 & 0x0380 ) == 0x0380 )
        {
            return NO_DESTADDRESS;
        }

        return pc + _signExtend( ( s << 20 ) | ( j2 << 19 ) | ( j1 << 18 ) | ( ( hw1 & 0x3f ) << 12 ) | ( ( hw2 & 0x7ff ) << 1 ), 21 );
    }

    if ( ( ( hw2 & 0xd000 ) == 0x9000 ) || ( ( hw2 & 0xd000 ) == 0xd000 ) )
    {
        /* Unconditional branch (T4) and branch with link */
        const uint32_t i1 = !( j1 ^ s );
        const uint32_t i2 = !( j2 ^ s );

        return pc + _signExtend( ( s << 24 ) | ( i1 << 23 ) | ( i2 << 22 ) | ( ( hw1 & 0x3ff ) << 12 ) | ( ( hw2 & 0x7ff ) << 1 ), 25 );
    }

    return NO_DESTADDRESS;
}
// ====================================================================================================
static const struct assyLineEntry *_instructionAt( struct symbolSetPriv *v, uint32_t addr )

/* Find out what the instruction at an address is, or return NULL if the image has no code there */

{
    struct assyIndex *e;
    unsigned int len = 0;
    symbolMemptr m;

    HASH_FIND_INT( v->assy, &addr, e );

    if ( e )
    {
        return &e->a;
    }

    m = symbolCodeAt( v->p, addr, &len );

    if ( ( !m ) || ( len < 2 ) )
    {
        return NULL;
    }

    const uint32_t hw1 = m[0] | ( m[1] << 8 );
    const bool is4Byte = ( ( hw1 & 0xe000 ) == 0xe000 ) && ( hw1 & 0x1800 );

    if ( ( is4Byte ) && ( len < 4 ) )
    {
        return NULL;
    }

    e = ( struct assyIndex * )calloc( 1, sizeof( struct assyIndex ) );
    MEMCHECK( e, NULL );
    e->addr = addr;
    e->a.addr = addr;
    e->a.is4Byte = is4Byte;
    e->a.codes = is4Byte ? ( ( hw1 << 16 ) | m[2] | ( m[3] << 8 ) ) : hw1;
    e->a.jumpdest = NO_DESTADDRESS;

#define MASKED_COMPARE(mask,compare) ( ( ( e->a.codes ) & ( mask ) ) == ( compare ) )

    /* The only way a subroutine will be called from gcc (See gcc source code file gcc/config/arm/thumb2.md) is */
    /* via blx reg, blxns reg. In theory it could also be done via direct manipulation of R15, but fortunately  */
    /* gcc doesn't pull tricks like that. It _will_ tail chain (with BX) though.                                */
    /* Also see https://gcc.gnu.org/onlinedocs/gccint/Machine-Desc.html                                         */

    /* Mark if this is a subroutine call (BL/BLX) */
    if (
                MASKED_COMPARE( 0xf800D000, 0xf000D000 ) ||  /* BL Encoding T1 */
                MASKED_COMPARE( 0xffffff80, 0x00004780 )     /* BLX rx */
    )
    {
        e->a.isSubCall = true;
        e->a.jumpdest = _branchDest( addr, e->a.codes, is4Byte );
    }

    /* Returns are selected via the function output_return_instruction in arm.c in the gcc source.              */
    /* Mark if instruction is a return (i.e. PC popped from stack)                                              */
    if (
                MASKED_COMPARE( 0xffd0a000, 0xe8908000 ) ||  /* LDM including PC */
                MASKED_COMPARE( 0xffffff00, 0x0000bd00 ) ||  /* POP PC Encoding T1 */
                MASKED_COMPARE( 0xffff8000, 0xe8bd8000 ) ||  /* POP PC Encoding T2 */
                MASKED_COMPARE( 0xffffffff, 0xf85dfb04 ) ||  /* POP PC Encoding T3 */
                MASKED_COMPARE( 0xffffffff, 0x000047f0 ) ||  /* BLX LR */
                MASKED_COMPARE( 0xffffffff, 0x00004770 )     /* BX LR */
    )
    {
        e->a.isReturn = true;
    }

    /* Finally, if this is a jump that might be taken, then get the jump destination */
    /* This is done by checking if the opcode is a valid jump in either 16 or 32 bit world */
    if (
                MASKED_COMPARE( 0xfff00000, 0xE8D00000 ) || /* TBB (T1) */
                MASKED_COMPARE( 0xfffff800, 0x0000e000 ) || /* Bc Label (T2) */
                MASKED_COMPARE( 0xfffff500, 0x0000b100 ) || /* CBNZ/CBZ      */
                MASKED_COMPARE( 0xfffff000, 0x0000d000 ) || /* Bc Label (T1) */
                MASKED_COMPARE( 0xf800d000, 0xf0009000 ) || /* Bc Label (T4) */
                ( MASKED_COMPARE( 0xf800d000, 0xf0008000 ) &&
                  ( !( MASKED_COMPARE( 0x03800000, 0x03800000 ) ) ) ) /* Bc Label (T3) (Excludes AL condition ) */
    )
    {
        e->a.isJump = true;
        e->a.jumpdest = _branchDest( addr, e->a.codes, is4Byte );
    }

    HASH_ADD_INT( v->assy, addr, e );
    return &e->a;
}
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Externally available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
bool SymbolCanDemangle( void )

{
    return symbolCanDemangle();
}
// ====================================================================================================
const char *SymbolFilename( struct SymbolSet *s, uint32_t index )

{
    const struct symbolSetPriv *v = ( const struct symbolSetPriv * )s->priv;

    return ( index < v->files.count ) ? v->files.names[index] : "NONE";
}
// ====================================================================================================
const char *SymbolFunction( struct SymbolSet *s, uint32_t index )

{
    const struct symbolSetPriv *v = ( const struct symbolSetPriv * )s->priv;

    switch ( index )
    {
        case FN_SLEEPING:
            return FN_SLEEPING_STR;

        case INTERRUPT:
            return FN_INTERRUPT_STR;

        default:
            return ( index < v->functions.count ) ? v->functions.names[index] : "NONE";
    }
}
// ====================================================================================================
bool SymbolLookup( struct SymbolSet *s, uint32_t addr, struct nameEntry *n )

/* Lookup function for address to line, and hence to function */

{
    assert( s );
    struct symbolSetPriv *v = ( struct symbolSetPriv * )s->priv;
    const struct symbolFunctionStore *f;
    const struct symbolLineStore *l;

    memset( n, 0, sizeof( struct nameEntry ) );
    n->assyLine = ASSY_NOT_FOUND;

    if ( ( addr & SPECIALS_MASK ) == SPECIALS_MASK )
    {
        /* Address is some sort of interrupt */
        n->fileindex = n->functionindex = n->addr = INTERRUPT;
        return true;
    }

    f = symbolFunctionAt( v->p, addr );
    l = symbolLineAt( v->p, addr );

    if ( !f )
    {
        /* This is not in the code of the image at all */
        n->addr = NO_FUNCTION;
        return false;
    }

    if ( !l )
    {
        /* Nothing claims this address, which is what happens to padding after the end of a routine. A listing */
        /* would show it under whatever line came before it, so that is where it is counted, provided that    */
        /* the line is part of the same function.                                                              */
        unsigned int lo = 0;
        unsigned int hi = v->p->nlines;

        while ( lo < hi )
        {
            const unsigned int mid = lo + ( hi - lo ) / 2;

            if ( symbolLineIndex( v->p, mid )->lowaddr <= addr )
            {
                lo = mid + 1;
            }
            else
            {
                hi = mid;
            }
        }

        if ( ( lo ) && ( symbolLineIndex( v->p, lo - 1 )->lowaddr >= f->lowaddr ) )
        {
            l = symbolLineIndex( v->p, lo - 1 );
        }
    }

    n->functionindex = _nameIndex( &v->functions, f->funcname, false );
    n->fileindex = l ? _nameIndex( &v->files, symbolGetFilename( v->p, l->filename ), false ) : 0;
    n->line = l ? l->startline : 0;
    n->addr = addr;

    if ( v->recordAssy )
    {
        n->assy = _instructionAt( v, addr );
        n->assyLine = n->assy ? 0 : ASSY_NOT_FOUND;
    }

    return true;
}
// ====================================================================================================
void SymbolSetDelete( struct SymbolSet **s )

/* Delete existing symbol set, by means of deleting all memory-allocated components of it first */

{
    if ( ( s ) && ( *s ) )
    {
        struct symbolSetPriv *v = ( struct symbolSetPriv * )( *s )->priv;
        struct assyIndex *e, *tmp;

        if ( v )
        {
            HASH_ITER( hh, v->assy, e, tmp )
            {
                HASH_DEL( v->assy, e );
                free( e );
            }

            _flushNames( &v->files );
            _flushNames( &v->functions );

            if ( v->p )
            {
                symbolDelete( v->p );
            }

            free( v );
        }

        free( *s );
        *s = NULL;
    }
}
// ====================================================================================================
bool SymbolSetValid( struct SymbolSet **s, char *filename )

/* Check if current symbol set remains valid */

{
    if ( !( *s ) )
    {
        return false;
    }

    if ( !symbolSetValid( ( ( struct symbolSetPriv * )( *s )->priv )->p ) )
    {
        SymbolSetDelete( s );
        return false;
    }

    return true;
}
// ====================================================================================================
enum symbolErr SymbolSetCreate( struct SymbolSet **ss, const char *filename, const char *deleteMaterial,
                                bool demanglecpp, bool recordAssy )

/* Create new symbol set by reading from elf file. If recordAssy is set then the code is kept as well, so that */
/* the instruction at an address can be reported.                                                              */

{
    const struct symbolOptions so =
    {
        .loadmem = recordAssy,
        .demangle = demanglecpp,
        .deleteMaterial = deleteMaterial,
        .labels = true
    };
    struct SymbolSet *s = ( struct SymbolSet * )calloc( 1, sizeof( struct SymbolSet ) );
    struct symbolSetPriv *v = ( struct symbolSetPriv * )calloc( 1, sizeof( struct symbolSetPriv ) );
    struct symbolFunctionStore *f;
    struct symbolLineStore *l;

    MEMCHECK( s, SYMBOL_UNSPECIFIED );
    MEMCHECK( v, SYMBOL_UNSPECIFIED );
    s->priv = v;
    v->recordAssy = recordAssy;
    v->p = symbolAcquireWith( filename, &so );

    if ( !v->p )
    {
        SymbolSetDelete( &s );
        *ss = NULL;
        return SYMBOL_NOELF;
    }

    /* Files and functions are known by number from here on, and things that have the same name have the same   */
    /* number. The numbers decide the order that things with the same count are reported in, so they are given */
    /* out in the order that the image has them. The first of each is for when there is no name to be had.     */
    _nameIndex( &v->functions, NO_FUNCTION_TXT, true );
    _nameIndex( &v->files, NO_FILE_TXT, true );

    for ( unsigned int i = 0; ( f = symbolFunctionIndex( v->p, i ) ); i++ )
    {
        _nameIndex( &v->functions, f->funcname, true );
    }

    for ( unsigned int i = 0; ( l = symbolLineIndex( v->p, i ) ); i++ )
    {
        _nameIndex( &v->files, symbolGetFilename( v->p, l->filename ), true );
    }

    s->fileCount = v->files.count;
    s->functionCount = v->functions.count;
    s->sourceCount = v->p->nlines;

    *ss = s;
    return SYMBOL_OK;
}
// ====================================================================================================
