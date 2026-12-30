/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Symbol recovery from elf file, without help from anything outside
 * =================================================================
 *
 * Functions and source lines come from the DWARF debug information. Where that has nothing to say
 * about a piece of code (no -g, or a library built without it) the functions come from the ELF symbol
 * table instead, so there is always a name to be had if the image has one at all.
 *
 * Disassembly is in loadelf_disassemble.c, so that nothing here needs a disassembler library.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <gelf.h>
#include <ctype.h>
#include <dwarf.h>
#include <libdwarf.h>

#include "loadelf.h"
#include "generics.h"
#include "readsource.h"

/* Not every libelf knows the Arm symbol types; the one that Homebrew supplies does not */
#ifndef STT_ARM_TFUNC
    #define STT_ARM_TFUNC (13)
#endif

#define DP_MAX_LINE_LEN (4095)
#define IS_INFO (true)
#define NO_OFFSET (~( Dwarf_Off )0)

static char _print_buffer[DP_MAX_LINE_LEN];

#ifdef HAVE_CXA_DEMANGLE
    /* This is the demangler of the C++ runtime, which is the same one that the binutils use */
    extern char *__cxa_demangle( const char *mangled, char *out, size_t *len, int *status );
#endif

/* A function as the ELF symbol table has it */
struct elfFunc
{
    symbolMemaddr addr;                    /* Where it starts */
    symbolMemaddr size;                    /* How long it is, or zero if the symbol table does not say */
    symbolMemaddr limit;                   /* Last address of the section that it is in */
    unsigned int  rank;                    /* Preference amongst several names for one address, lowest wins */
    unsigned int  section;                 /* The section that it is in */
    unsigned char type;                    /* What the symbol table says it is (STT_...) */
    unsigned char bind;                    /* ...and who can see it (STB_...) */
    char         *name;                    /* What it is called */
};

struct elfFuncs
{
    struct elfFunc *f;                     /* The functions, sorted by address and then rank */
    unsigned int n;                        /* ...and how many of them there are */
    unsigned int alloc;                    /* ...and how many there is room for */
    symbolMemaddr addrMask;                /* The bits of the address of a function that are address */
};

/* A range of addresses, the last of which is one before high */
struct addrRange
{
    Dwarf_Addr low;
    Dwarf_Addr high;
};

/* What is known about the compilation unit that is being worked through */
struct cuContext
{
    Dwarf_Debug dbg;
    unsigned int filenameN;                /* Name of the file that the unit was compiled from */
    unsigned int producerN;                /* What compiled it */
    Dwarf_Unsigned lineVersion;            /* DWARF version of the line table of the unit */
    char **srcfiles;                       /* Files named by the line table of the unit */
    Dwarf_Signed nsrcfiles;                /* ...and how many of them there are */
    const struct elfFuncs *ef;             /* Functions that the ELF symbol table has */
    bool demangle;                         /* Are demangled names wanted? */
};

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Internal routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================

static int _compareMem( const void *a, const void *b )
{
    const symbolMemaddr as = ( ( struct symbolMemoryStore * )a )->start;
    const symbolMemaddr bs = ( ( struct symbolMemoryStore * )b )->start;

    if ( as < bs )
    {
        return -1;
    }

    if ( as > bs )
    {
        return 1;
    }

    return 0;
}

// ====================================================================================================

static int _compareFunc( const void *a, const void *b )
{
    const symbolMemaddr as = ( *( struct symbolFunctionStore ** )a )->lowaddr;
    const symbolMemaddr bs = ( *( struct symbolFunctionStore ** )b )->lowaddr;

    if ( as < bs )
    {
        return -1;
    }

    if ( as > bs )
    {
        return 1;
    }

    return 0;
}

// ====================================================================================================

static int _matchFunc( const void *a, const void *b )
{
    const symbolMemaddr key = *( const symbolMemaddr * )a;
    const symbolMemaddr as = ( *( struct symbolFunctionStore ** )b )->lowaddr;
    const symbolMemaddr ae = ( *( struct symbolFunctionStore ** )b )->highaddr;

    if ( key < as )
    {
        return -1;
    }

    if ( key > ae )
    {
        return 1;
    }

    return 0;
}

// ====================================================================================================

static int _compareLineMem( const void *a, const void *b )

{
    const symbolMemaddr as = ( *( struct symbolLineStore ** )a )->lowaddr;
    const symbolMemaddr bs = ( *( struct symbolLineStore ** )b )->lowaddr;

    if ( as < bs )
    {
        return -1;
    }

    if ( as > bs )
    {
        return 1;
    }

    return 0;
}

// ====================================================================================================

static int _matchLine( const void *a, const void *b )
{
    const symbolMemaddr key = *( const symbolMemaddr * )a;
    const symbolMemaddr as = ( *( struct symbolLineStore ** )b )->lowaddr;
    const symbolMemaddr ae = ( *( struct symbolLineStore ** )b )->highaddr;

    if ( key < as )
    {
        return -1;
    }

    if ( key > ae )
    {
        return 1;
    }

    return 0;
}
// ====================================================================================================

static int _compareElfFunc( const void *a, const void *b )

{
    const struct elfFunc *fa = ( const struct elfFunc * )a;
    const struct elfFunc *fb = ( const struct elfFunc * )b;

    if ( fa->addr != fb->addr )
    {
        return ( fa->addr < fb->addr ) ? -1 : 1;
    }

    if ( fa->rank != fb->rank )
    {
        return ( fa->rank < fb->rank ) ? -1 : 1;
    }

    return 0;
}

// ====================================================================================================

static int _compareElfLabel( const void *a, const void *b )

/* Put labels into address order. Where there are several for the one address the best of them comes first, */
/* and best is what objdump takes it to be, so that the name used for a place is the one that a disassembly */
/* listing has for it. (These are the tests in compare_symbols in objdump.c of the binutils, in the order   */
/* that they are made there.)                                                                               */

{
    const struct elfFunc *fa = ( const struct elfFunc * )a;
    const struct elfFunc *fb = ( const struct elfFunc * )b;
    const size_t la = strlen( fa->name );
    const size_t lb = strlen( fb->name );
    int ta, tb;

    if ( fa->addr != fb->addr )
    {
        return ( fa->addr < fb->addr ) ? -1 : 1;
    }

    if ( fa->section != fb->section )
    {
        return ( fa->section < fb->section ) ? -1 : 1;
    }

#define LAST_IF(x,y) ta = ( x ); tb = ( y ); if ( ta != tb ) { return ta ? 1 : -1; }
#define FIRST_IF(x,y) ta = ( x ); tb = ( y ); if ( ta != tb ) { return ta ? -1 : 1; }
#define IS_FUNC(f) ( ( ( f )->type == STT_FUNC ) || ( ( f )->type == STT_ARM_TFUNC ) )
#define IS_FILE(n,l) ( ( ( l ) > 2 ) && ( ( n )[( l ) - 2] == '.' ) && ( ( ( n )[( l ) - 1] == 'o' ) || ( ( n )[( l ) - 1] == 'a' ) ) )

    /* Markers left by old compilers, and things that look like the names of files, say nothing useful */
    LAST_IF( ( strstr( fa->name, "gnu_compiled" ) != NULL ) || ( strstr( fa->name, "gcc2_compiled" ) != NULL ),
             ( strstr( fb->name, "gnu_compiled" ) != NULL ) || ( strstr( fb->name, "gcc2_compiled" ) != NULL ) );
    LAST_IF( IS_FILE( fa->name, la ), IS_FILE( fb->name, lb ) );

    /* Functions, then objects, then whatever the whole program can see, before the rest */
    FIRST_IF( IS_FUNC( fa ), IS_FUNC( fb ) );
    FIRST_IF( fa->type == STT_OBJECT, fb->type == STT_OBJECT );
    LAST_IF( fa->bind == STB_LOCAL, fb->bind == STB_LOCAL );
    FIRST_IF( fa->bind == STB_GLOBAL, fb->bind == STB_GLOBAL );

    /* The larger of two, then one that does not look like the name of a section, then by the alphabet */
    if ( fa->size != fb->size )
    {
        return ( fa->size > fb->size ) ? -1 : 1;
    }

    LAST_IF( fa->name[0] == '.', fb->name[0] == '.' );
    return strcmp( fa->name, fb->name );
}

// ====================================================================================================

static struct elfFunc *_addElfSymbol( struct elfFuncs *ef )

/* Make room for one more symbol in a list of them, and return it */

{
    if ( ef->n == ef->alloc )
    {
        ef->alloc = ef->alloc ? ef->alloc * 2 : 256;
        ef->f = ( struct elfFunc * )realloc( ef->f, sizeof( struct elfFunc ) * ef->alloc );

        if ( !ef->f )
        {
            genericsExit( -1, "Memory allocation failure" EOL );
        }
    }

    memset( &ef->f[ef->n], 0, sizeof( struct elfFunc ) );
    return &ef->f[ef->n++];
}

// ====================================================================================================

static bool _isSpecialSymbol( const char *name )

/* Is this one of the symbols that mark out what kind of thing follows ($t, $d and so on) and are not names at all? */

{
    return ( ( name[0] == '$' ) && ( name[1] ) && ( strchr( "atdpbfmvx", name[1] ) ) && ( ( !name[2] ) || ( name[2] == '.' ) ) );
}

// ====================================================================================================

static char *_demangle( const char *name )

/* Return a malloced, demangled, version of name. NULL if it is not a mangled name, or there is no demangler. */

{
#ifdef HAVE_CXA_DEMANGLE
    int status = -1;

    if ( ( name ) && ( name[0] == '_' ) && ( name[1] == 'Z' ) )
    {
        char *d = __cxa_demangle( name, NULL, NULL, &status );

        if ( ( status == 0 ) && ( d ) )
        {
            return d;
        }

        free( d );
    }

#endif
    return NULL;
}

// ====================================================================================================

static void _freeFunction( struct symbolFunctionStore *f )

{
    free( f->funcname );
    free( f->manglename );
    free( f->line );
    free( f );
}

// ====================================================================================================

static struct symbolFunctionStore *_addFunction( struct symbol *p, const char *name, const char *manglename, bool demangle,
        symbolMemaddr low, symbolMemaddr high )

/* Add a function to the table, which is left unsorted, and return it so that the rest can be filled in */

{
    struct symbolFunctionStore *f = ( struct symbolFunctionStore * )calloc( 1, sizeof( struct symbolFunctionStore ) );
    p->func = ( struct symbolFunctionStore ** )realloc( p->func, sizeof( struct symbolFunctionStore * ) * ( p->nfunc + 1 ) );

    if ( ( !f ) || ( !p->func ) )
    {
        genericsExit( -1, "Memory allocation failure" EOL );
    }

    p->func[p->nfunc++] = f;

    f->funcname = demangle ? _demangle( manglename ) : NULL;

    if ( !f->funcname )
    {
        f->funcname = strdup( name );
    }

    f->manglename = manglename ? strdup( manglename ) : NULL;
    f->lowaddr    = low;
    f->highaddr   = high;
    return f;
}

// ====================================================================================================

static bool _readElf( struct symbol *p, bool loadmem, struct elfFuncs *ef, struct elfFuncs *el )

/* Collect what is wanted from the ELF itself; the contents of the program sections, if they were asked for, */
/* the functions that the symbol table has and, if el is given, every label that it has in a code section.   */

{
    Elf *e;
    Elf_Scn *scn = NULL;
    GElf_Shdr shdr;
    GElf_Ehdr ehdr;
    size_t shstrndx;
    char *name;
    bool retval = false;

    if ( elf_version( EV_CURRENT ) == EV_NONE )
    {
        fprintf( stderr, "ELF library initialization failed : %s\n", elf_errmsg ( -1 ) );
        return false;
    }

    if ( ( e = elf_begin( p->fd, ELF_C_READ, NULL ) ) == NULL )
    {
        return false;
    }

    /* A file that is not an ELF, or not all there yet, is not worth a message; it may well be on its way */
    if ( ( elf_kind( e ) != ELF_K_ELF ) || ( gelf_getehdr( e, &ehdr ) != &ehdr ) || ( elf_getshdrstrndx( e, &shstrndx ) != 0 ) )
    {
        goto terminate;
    }

    /* Function symbols for Thumb code have bit 0 set. It is not part of the address. */
    const symbolMemaddr addrMask = ef->addrMask = ( ehdr.e_machine == EM_ARM ) ? ~( ( symbolMemaddr )1 ) : ~( ( symbolMemaddr )0 );

    /* Iterate over the sections */
    while ( ( scn = elf_nextscn( e, scn ) ) != NULL )
    {
        if ( gelf_getshdr( scn, &shdr ) != &shdr )
        {
            fprintf( stderr, "getshdr () failed : %s\n", elf_errmsg( -1 ) );
            goto terminate;
        }

        if ( ( loadmem ) && ( shdr.sh_flags & SHF_ALLOC ) && ( shdr.sh_type == SHT_PROGBITS ) )
        {
            Elf_Data *data = NULL;

            if ( ( name = elf_strptr ( e, shstrndx, shdr.sh_name ) ) == NULL )
            {
                fprintf( stderr, " elf_strptr () failed : %s\n", elf_errmsg ( -1 ) );
                goto terminate;
            }

            /* This is program code or data; Allocate a new section */
            if ( ( ( data = elf_rawdata ( scn, data ) ) != NULL ) && ( data->d_buf ) && ( data->d_size >= shdr.sh_size ) )
            {
                p->mem = ( struct symbolMemoryStore * )realloc( p->mem, ( p->nsect_mem + 1 ) * sizeof( struct symbolMemoryStore ) );
                struct symbolMemoryStore *n = p->mem + p->nsect_mem;
                p->nsect_mem++;

                n->start = shdr.sh_addr;
                n->len   = shdr.sh_size;
                n->name  = strdup( name );
                n->data  = ( uint8_t * )malloc( n->len ? n->len : 1 );
                memmove( n->data, data->d_buf, n->len );
            }
        }

        if ( ( shdr.sh_type == SHT_SYMTAB ) && ( shdr.sh_entsize ) )
        {
            Elf_Data *data = elf_getdata( scn, NULL );
            size_t count = shdr.sh_size / shdr.sh_entsize;

            for ( size_t i = 0; ( data ) && ( i < count ); i++ )
            {
                GElf_Sym sym;
                GElf_Shdr inhdr;
                Elf_Scn *in;
                const char *sname;
                struct elfFunc *n;

                /* It has to be something that is actually in this image */
                if ( ( gelf_getsym( data, i, &sym ) != &sym ) || ( sym.st_shndx == SHN_UNDEF ) || ( sym.st_shndx >= SHN_LORESERVE ) )
                {
                    continue;
                }

                const unsigned char type = GELF_ST_TYPE( sym.st_info );
                const bool isFunction = ( type == STT_FUNC ) || ( ( ehdr.e_machine == EM_ARM ) && ( type == STT_ARM_TFUNC ) );

                if ( ( !( in = elf_getscn( e, sym.st_shndx ) ) ) || ( gelf_getshdr( in, &inhdr ) != &inhdr ) ||
                        ( !( inhdr.sh_flags & SHF_ALLOC ) ) || ( !inhdr.sh_size ) )
                {
                    continue;
                }

                if ( ( !( sname = elf_strptr( e, shdr.sh_link, sym.st_name ) ) ) || ( !*sname ) )
                {
                    continue;
                }

                const GElf_Addr addr = isFunction ? ( sym.st_value & ~( ( GElf_Addr )( ~addrMask ) ) ) : sym.st_value;
                const GElf_Addr limit = inhdr.sh_addr + inhdr.sh_size - 1;

                if ( ( addr < inhdr.sh_addr ) || ( addr > limit ) )
                {
                    continue;
                }

                /* Two lists are kept. Everything that could be the name of a place in the code goes into one, and */
                /* that is only wanted if it was asked for. The functions go into the other.                       */
                for ( int which = 0; which < 2; which++ )
                {
                    struct elfFuncs *list = which ? ef : el;

                    if ( !list )
                    {
                        continue;
                    }

                    if ( list == el )
                    {
                        if ( ( !( inhdr.sh_flags & SHF_EXECINSTR ) ) || ( inhdr.sh_type == SHT_NOBITS ) || ( type == STT_SECTION ) ||
                                ( type == STT_FILE ) || ( _isSpecialSymbol( sname ) ) )
                        {
                            continue;
                        }
                    }
                    else if ( !isFunction )
                    {
                        continue;
                    }

                    n = _addElfSymbol( list );
                    n->addr    = addr;
                    n->limit   = limit;
                    n->size    = ( sym.st_size > limit - addr + 1 ) ? limit - addr + 1 : sym.st_size;
                    n->name    = strdup( sname );
                    n->section = sym.st_shndx;
                    n->type    = type;
                    n->bind    = GELF_ST_BIND( sym.st_info );

                    /* If there are several names for the same place then one that the whole program can see is the best */
                    /* of them, and a weak one is the worst; that is most likely the default for something that is absent. */
                    n->rank    = ( n->bind == STB_GLOBAL ) ? 0 : ( n->bind == STB_LOCAL ) ? 1 : 2;
                }
            }
        }
    }

    /* Sort mem sections into order so it's straightforward to find matches */
    if ( p->nsect_mem )
    {
        qsort( p->mem, p->nsect_mem, sizeof( struct symbolMemoryStore ), _compareMem );
    }

    if ( ef->n )
    {
        qsort( ef->f, ef->n, sizeof( struct elfFunc ), _compareElfFunc );
    }

    if ( ( el ) && ( el->n ) )
    {
        qsort( el->f, el->n, sizeof( struct elfFunc ), _compareElfLabel );
    }

    p->cachedSearchIndex = -1;
    retval = true;

terminate:
    elf_end( e );
    return retval;
}

// ====================================================================================================

static const struct elfFunc *_elfFunctionAt( const struct elfFuncs *ef, symbolMemaddr addr )

/* Return the first of the functions that the ELF symbol table has starting at this address, or NULL. */
/* If there are any more of them then they follow on from it.                                         */

{
    unsigned int lo = 0;
    unsigned int hi = ef->n;

    while ( lo < hi )
    {
        unsigned int mid = lo + ( hi - lo ) / 2;

        if ( ef->f[mid].addr < addr )
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }

    return ( ( lo < ef->n ) && ( ef->f[lo].addr == addr ) ) ? &ef->f[lo] : NULL;
}

// ====================================================================================================

static bool _elfHasFunction( const struct elfFuncs *ef, symbolMemaddr addr, const char *name, const char *manglename )

/* Is there a function of this name at this address, according to the ELF symbol table? */

{
    for ( const struct elfFunc *f = _elfFunctionAt( ef, addr ); ( f ) && ( f < &ef->f[ef->n] ) && ( f->addr == addr ); f++ )
    {
        if ( ( ( name ) && ( !strcmp( f->name, name ) ) ) || ( ( manglename ) && ( !strcmp( f->name, manglename ) ) ) )
        {
            return true;
        }
    }

    return false;
}

// ====================================================================================================

int _findOrAddString( const char *stringToFindorAdd, char ***table, unsigned int *elementCount )

{
    /* Find the string in the specified table (and return its index) or create a new string record and return that index */
    for ( int i = 0; i < *elementCount; i++ )
    {
        if ( !strcmp( ( *table )[i], stringToFindorAdd ) )
        {
            return i;
        }
    }

    /* This string doesn't exist...add it and then return the index */
    *table = ( char ** )realloc( *table, sizeof( char * ) * ( ( *elementCount ) + 1 ) );
    ( *table )[*elementCount] = strdup( stringToFindorAdd );

    ( *elementCount )++;
    return ( *elementCount ) - 1;
}

// ====================================================================================================

#ifdef TESTING_LOADELF
static void _dump_die_attribs( Dwarf_Debug dbg, Dwarf_Die die )

{
    Dwarf_Attribute *attrs;
    Dwarf_Signed attr_count;
    const char *name;

    if ( DW_DLV_OK != dwarf_attrlist( die, &attrs, &attr_count, 0 ) )
    {
        fprintf( stderr, "Requesting attributes failed\n" );
        return;
    }

    // Iterate through attributes
    for ( int i = 0; i < attr_count; ++i )
    {
        Dwarf_Half attr;
        Dwarf_Attribute attr_ptr = attrs[i];

        if ( DW_DLV_OK != dwarf_whatattr( attr_ptr, &attr, 0 ) )
        {
            fprintf( stderr, "Failed to itentify attribute\n" );
            goto terminate;
        }

        dwarf_get_AT_name( attr, &name );
        fprintf( stderr, "Attribute Name: %s\n", name );
    }

    // Free attribute list
terminate:
    dwarf_dealloc( dbg, attrs, DW_DLA_LIST );
}
#endif

// ====================================================================================================

static bool _isAbsPath( const char *p );

// ====================================================================================================

static unsigned int _lineFilename( struct symbol *p, Dwarf_Debug dbg, Dwarf_Line_Context context, Dwarf_Line line, unsigned int **cache,
                                   Dwarf_Unsigned *cacheLen )

/* Get the name of the file that a row of the line table is for. The name is put together from the parts in the */
/* header of the table in the same way that the binutils do it, so that it is spelt as objdump and addr2line    */
/* spell it (with a compilation directory of . and a directory entry of . the answer really is ././file).       */
/* There are only a few files and a lot of rows, so what has been worked out already is kept in the cache (as   */
/* one more than the index of the name, so that zero can mean that it is not there yet).                        */

{
    Dwarf_Unsigned fileno = 0;
    Dwarf_Unsigned dirno = 0;
    const char *name = NULL;
    const char *subdir = NULL;
    const char *dir = NULL;
    char *made = NULL;
    char *whole;
    unsigned int r;
    Dwarf_Error err = NULL;

    if ( ( DW_DLV_OK == dwarf_line_srcfileno( line, &fileno, 0 ) ) && ( fileno < *cacheLen ) && ( ( *cache )[fileno] ) )
    {
        return ( *cache )[fileno] - 1;
    }

    /* The library is given somewhere to put its complaints, because otherwise it makes them out loud */
    if ( DW_DLV_OK != dwarf_srclines_files_data_b( context, ( Dwarf_Signed )fileno, &name, &dirno, NULL, NULL, NULL, &err ) )
    {
        dwarf_dealloc_error( dbg, err );
        err = NULL;
        name = NULL;
    }
    else
    {
        if ( ( name ) && ( !_isAbsPath( name ) ) )
        {
            /* An index that the table does not have gets refused, which covers the 'no directory' of the older versions */
            if ( DW_DLV_OK != dwarf_srclines_include_dir_data( context, ( Dwarf_Signed )dirno, &subdir, &err ) )
            {
                dwarf_dealloc_error( dbg, err );
                err = NULL;
                subdir = NULL;
            }

            if ( ( !subdir ) || ( !_isAbsPath( subdir ) ) )
            {
                if ( DW_DLV_OK != dwarf_srclines_comp_dir( context, &dir, &err ) )
                {
                    dwarf_dealloc_error( dbg, err );
                    err = NULL;
                    dir = NULL;
                }
            }

            if ( !dir )
            {
                dir = subdir;
                subdir = NULL;
            }

            if ( dir )
            {
                made = ( char * )malloc( strlen( dir ) + ( subdir ? strlen( subdir ) : 0 ) + strlen( name ) + 3 );

                if ( !made )
                {
                    genericsExit( -1, "Memory allocation failure" EOL );
                }

                sprintf( made, "%s/%s%s%s", dir, subdir ? subdir : "", subdir ? "/" : "", name );
                name = made;
            }
        }
    }

    if ( !name )
    {
        /* The table would not say, so take what the library makes of it */
        if ( DW_DLV_OK != dwarf_linesrc( line, &whole, 0 ) )
        {
            whole = "";
        }

        name = whole;
    }

    r = _findOrAddString( name, &p->stringTable[PT_FILENAME],  &p->tableLen[PT_FILENAME] );
    free( made );

    if ( fileno < 4096 )
    {
        if ( fileno >= *cacheLen )
        {
            *cache = ( unsigned int * )realloc( *cache, sizeof( unsigned int ) * ( fileno + 1 ) );

            if ( !*cache )
            {
                genericsExit( -1, "Memory allocation failure" EOL );
            }

            memset( &( *cache )[*cacheLen], 0, sizeof( unsigned int ) * ( fileno + 1 - *cacheLen ) );
            *cacheLen = fileno + 1;
        }

        ( *cache )[fileno] = r + 1;
    }

    return r;
}

// ====================================================================================================

static void _getSourceLines( struct symbol *p, Dwarf_Debug dbg, Dwarf_Die die, Dwarf_Addr zeroEnd )

/* Collect the source lines of a compilation unit. zeroEnd is the address after the end of the function that the */
/* unit has at address zero, or zero if it does not have one (most do not).                                     */


{
    Dwarf_Unsigned version;
    Dwarf_Line_Context linecontext;
    Dwarf_Line *linebuf;
    Dwarf_Signed linecount;
    Dwarf_Small tc;
    Dwarf_Addr line_addr;
    bool zero_start_dont_store;
    unsigned int *nameCache = NULL;
    Dwarf_Unsigned nameCacheLen = 0;
    Dwarf_Unsigned line_num;

    /* Now, for each source line, pull it into the line storage */
    if ( DW_DLV_OK == dwarf_srclines_b( die, &version, &tc, &linecontext, 0 ) )
    {
        dwarf_srclines_from_linecontext( linecontext, &linebuf, &linecount, 0 );
        zero_start_dont_store = false;
        int seqStart = p->nlines;

        /* Lines that start at address zero are thrown away, below. If there really is code at zero then the lines */
        /* for it are wanted, so find the run of lines that it is. That is the one that ends where the function   */
        /* at zero ends or, if there is not one of those, the only one that goes on past there.                   */
        int believed = -1;
        int candidates = 0;
        bool exact = false;

        for ( int i = 0, first = 0; ( zeroEnd ) && ( i < linecount ); ++i )
        {
            Dwarf_Bool endseq = 0;
            Dwarf_Addr firstAddr = 1;

            dwarf_lineendsequence( linebuf[i], &endseq, 0 );

            if ( endseq )
            {
                dwarf_lineaddr( linebuf[i], &line_addr, 0 );
                dwarf_lineaddr( linebuf[first], &firstAddr, 0 );

                if ( ( first < i ) && ( !firstAddr ) && ( line_addr >= zeroEnd ) && ( !exact ) )
                {
                    exact = ( line_addr == zeroEnd );
                    believed = first;
                    candidates++;
                }

                first = i + 1;
            }
        }

        if ( ( !exact ) && ( candidates != 1 ) )
        {
            believed = -1;
        }

        int rowStart = 0;

        /* The lines come in runs, each for a block of code and each finished off by an end of sequence row. A run  */
        /* that starts at address zero is for code that the linker threw away, and all of it is disposed of, unless */
        /* it is the one found above.                                                                               */
        for ( int i = 0; i < linecount; ++i )
        {
            dwarf_lineaddr( linebuf[i], &line_addr, 0 );

            Dwarf_Bool endseq = 0;
            dwarf_lineendsequence( linebuf[i], &endseq, 0 );

            if ( endseq )
            {
                /* End of sequence rows mark the first address _after_ a block of code, with the line number of the */
                /* code before it. Storing them would steal the first line of whatever follows on in memory, but   */
                /* they do tell us where the lines of this block stop. Without that the last line of a block       */
                /* would appear to cover everything up to the start of the next block, however far.                */
                /* A line that starts where the block stops covers nothing at all. If it were left in it would be */
                /* taken for the first line of whatever follows on in memory.                                    */
                while ( ( p->nlines > seqStart ) && ( p->line[p->nlines - 1]->lowaddr >= line_addr ) )
                {
                    free( p->line[--p->nlines] );
                }

                for ( int j = seqStart; j < p->nlines; j++ )
                {
                    p->line[j]->highaddr = line_addr - 1;
                }

                seqStart = p->nlines;
                rowStart = i + 1;
                continue;
            }

            if ( i == rowStart )
            {
                zero_start_dont_store = ( ( !line_addr ) && ( rowStart != believed ) );
            }

            if ( !zero_start_dont_store )
            {
                dwarf_lineno( linebuf[i], &line_num, 0 );

                struct symbolLineStore *newLine;

                if ( ( p->nlines > seqStart ) && ( p->line[p->nlines - 1]->lowaddr == line_addr ) )
                {
                    /* More than one row for the same address. The last one is the one that counts; that is how the */
                    /* line number program is defined, and what every other consumer of it shows for the address.  */
                    newLine = p->line[p->nlines - 1];
                }
                else
                {
                    p->line = ( struct symbolLineStore ** )realloc( p->line, sizeof( struct symbolLineStore * ) * ( p->nlines + 1 ) );
                    newLine = p->line[p->nlines] = ( struct symbolLineStore * )calloc( 1, sizeof( struct symbolLineStore ) );
                    p->nlines++;
                }

                newLine->startline = line_num;
                newLine->lowaddr = line_addr;
                newLine->isinline = true;
                newLine->filename = _lineFilename( p, dbg, linecontext, linebuf[i], &nameCache, &nameCacheLen );
            }
        }

        free( nameCache );
        dwarf_srclines_dealloc_b( linecontext );
    }
}

// ====================================================================================================

static void _dwarf_print( void *p, const char *line )

{
    fprintf( stderr, "%s", line );
}

// ====================================================================================================

static void _addRange( struct addrRange **r, unsigned int *n, Dwarf_Addr low, Dwarf_Addr high )

{
    if ( high > low )
    {
        *r = ( struct addrRange * )realloc( *r, sizeof( struct addrRange ) * ( *n + 1 ) );

        if ( !*r )
        {
            genericsExit( -1, "Memory allocation failure" EOL );
        }

        ( *r )[*n].low = low;
        ( *r )[*n].high = high;
        ( *n )++;
    }
}

// ====================================================================================================

static unsigned int _dieRanges( Dwarf_Debug dbg, Dwarf_Die die, struct addrRange **ranges )

/* Collect the address ranges of a die that is not all in one place (DW_AT_ranges). A function is like that */
/* when the compiler has moved the parts of it that are rarely run out of the way. Returns how many there  */
/* are, in a table that the caller is to free.                                                             */

{
    Dwarf_Attribute attr;
    Dwarf_Half form = 0;
    Dwarf_Half version = 0;
    Dwarf_Half offsetSize = 0;
    unsigned int n = 0;

    *ranges = NULL;

    if ( DW_DLV_OK != dwarf_attr( die, DW_AT_ranges, &attr, 0 ) )
    {
        return 0;
    }

    if ( ( DW_DLV_OK == dwarf_whatform( attr, &form, 0 ) ) && ( DW_DLV_OK == dwarf_get_version_of_die( die, &version, &offsetSize ) ) )
    {
        if ( version >= 5 )
        {
            /* These are in .debug_rnglists, and the library works out the addresses */
            Dwarf_Unsigned ref = 0;
            Dwarf_Off off = 0;
            Dwarf_Rnglists_Head head;
            Dwarf_Unsigned count = 0;
            Dwarf_Unsigned setOffset = 0;
            int res;

            if ( form == DW_FORM_rnglistx )
            {
                res = dwarf_formudata( attr, &ref, 0 );
            }
            else
            {
                res = dwarf_global_formref( attr, &off, 0 );
                ref = off;
            }

            if ( ( DW_DLV_OK == res ) && ( DW_DLV_OK == dwarf_rnglists_get_rle_head( attr, form, ref, &head, &count, &setOffset, 0 ) ) )
            {
                for ( Dwarf_Unsigned i = 0; i < count; i++ )
                {
                    unsigned int len = 0;
                    unsigned int rle = 0;
                    Dwarf_Unsigned raw1 = 0;
                    Dwarf_Unsigned raw2 = 0;
                    Dwarf_Unsigned cooked1 = 0;
                    Dwarf_Unsigned cooked2 = 0;
                    Dwarf_Bool unavailable = 0;

                    if ( ( DW_DLV_OK != dwarf_get_rnglists_entry_fields_a( head, i, &len, &rle, &raw1, &raw2, &unavailable, &cooked1, &cooked2, 0 ) ) ||
                            ( rle == DW_RLE_end_of_list ) )
                    {
                        break;
                    }

                    if ( ( rle != DW_RLE_base_address ) && ( rle != DW_RLE_base_addressx ) && ( !unavailable ) )
                    {
                        _addRange( ranges, &n, cooked1, cooked2 );
                    }
                }

                dwarf_dealloc_rnglists_head( head );
            }
        }
        else
        {
            /* These are in .debug_ranges, as offsets from a base that starts out as the start of the unit */
            Dwarf_Off off = 0;
            Dwarf_Off realOffset = 0;
            Dwarf_Unsigned udata = 0;
            Dwarf_Ranges *buf = NULL;
            Dwarf_Signed count = 0;
            Dwarf_Unsigned bytes = 0;
            Dwarf_Bool known = 0;
            Dwarf_Bool present = 0;
            Dwarf_Unsigned base = 0;
            Dwarf_Unsigned cuOffset = 0;

            dwarf_get_ranges_baseaddress( dbg, die, &known, &base, &present, &cuOffset, 0 );

            if ( !known )
            {
                base = 0;
            }

            if ( DW_DLV_OK != dwarf_global_formref( attr, &off, 0 ) )
            {
                /* DWARF3 has the offset as a plain number */
                off = ( DW_DLV_OK == dwarf_formudata( attr, &udata, 0 ) ) ? udata : NO_OFFSET;
            }

            if ( ( off != NO_OFFSET ) && ( DW_DLV_OK == dwarf_get_ranges_b( dbg, off, die, &realOffset, &buf, &count, &bytes, 0 ) ) )
            {
                for ( Dwarf_Signed i = 0; i < count; i++ )
                {
                    if ( buf[i].dwr_type == DW_RANGES_ENTRY )
                    {
                        _addRange( ranges, &n, base + buf[i].dwr_addr1, base + buf[i].dwr_addr2 );
                    }
                    else if ( buf[i].dwr_type == DW_RANGES_ADDRESS_SELECTION )
                    {
                        base = buf[i].dwr_addr2;
                    }
                    else
                    {
                        break;
                    }
                }

                dwarf_dealloc_ranges( dbg, buf, count );
            }
        }
    }

    dwarf_dealloc_attribute( attr );
    return n;
}

// ====================================================================================================

static bool _dieNumber( Dwarf_Die die, Dwarf_Half attrTag, Dwarf_Unsigned *value )

/* Get an attribute of a die that is a plain number, if it has it */

{
    Dwarf_Attribute attr;
    bool retval = false;

    if ( DW_DLV_OK == dwarf_attr( die, attrTag, &attr, 0 ) )
    {
        retval = ( DW_DLV_OK == dwarf_formudata( attr, value, 0 ) );
        dwarf_dealloc_attribute( attr );
    }

    return retval;
}

// ====================================================================================================

static bool _dieReference( Dwarf_Debug dbg, Dwarf_Die die, Dwarf_Half attrTag, Dwarf_Die *referenced, bool *otherUnit )

/* Follow an attribute of a die that refers to another die, if it has it. A reference to somewhere outside */
/* of the compilation unit is flagged, because numbered things (files) in there are numbered differently.  */

{
    Dwarf_Attribute attr;
    Dwarf_Off offset;
    Dwarf_Half form = 0;
    bool retval = false;

    if ( DW_DLV_OK == dwarf_attr( die, attrTag, &attr, 0 ) )
    {
        if ( ( DW_DLV_OK == dwarf_global_formref( attr, &offset, 0 ) ) &&
                ( DW_DLV_OK == dwarf_offdie_b( dbg, offset, IS_INFO, referenced, 0 ) ) )
        {
            retval = true;

            if ( ( DW_DLV_OK == dwarf_whatform( attr, &form, 0 ) ) && ( form == DW_FORM_ref_addr ) )
            {
                *otherUnit = true;
            }
        }

        dwarf_dealloc_attribute( attr );
    }

    return retval;
}

// ====================================================================================================

static void _processFunctionDie( struct symbol *p, const struct cuContext *c, Dwarf_Die die )

{
    char *name = NULL;
    char *manglename = NULL;
    Dwarf_Addr h = 0;
    Dwarf_Addr l = 0;
    enum Dwarf_Form_Class formclass = DW_FORM_CLASS_UNKNOWN;

    Dwarf_Attribute attr_data;
    bool isinline = false;
    bool otherUnit = false;

    Dwarf_Die specification_die = die;
    Dwarf_Die abstract_origin_die = NULL;
    Dwarf_Die found = NULL;

    struct addrRange single;
    struct addrRange *ranges = NULL;
    unsigned int nranges = 0;

    /* See if this is an out of line instance of an inline function, the details are with its origin if so */
    if ( _dieReference( c->dbg, die, DW_AT_abstract_origin, &abstract_origin_die, &otherUnit ) )
    {
        isinline = true;
    }

    /* Get the possibly mangled linkage name if it exists */
    if ( DW_DLV_OK == dwarf_attr( die, DW_AT_linkage_name, &attr_data, 0 ) )
    {
        dwarf_formstring( attr_data, &manglename, 0 );
    }

    if ( ( DW_DLV_OK != dwarf_diename( die, &name, 0 ) ) && ( abstract_origin_die ) )
    {
        /* Name is with the origin, or with whatever that is a specification of (dealt with below) */
        specification_die = abstract_origin_die;

        if ( ( !manglename ) && ( DW_DLV_OK == dwarf_attr( specification_die, DW_AT_linkage_name, &attr_data, 0 ) ) )
        {
            dwarf_formstring( attr_data, &manglename, 0 );
        }

        if ( DW_DLV_OK != dwarf_diename( specification_die, &name, 0 ) )
        {
            name = NULL;
        }
    }

    /* The declaration that this is the definition of, if it was declared somewhere else (in a class, say) */
    if ( _dieReference( c->dbg, specification_die, DW_AT_specification, &found, &otherUnit ) )
    {
        if ( ( !name ) && ( DW_DLV_OK != dwarf_diename( found, &name, 0 ) ) )
        {
            name = NULL;
        }

        if ( ( !manglename ) && ( DW_DLV_OK == dwarf_attr( found, DW_AT_linkage_name, &attr_data, 0 ) ) )
        {
            dwarf_formstring( attr_data, &manglename, 0 );
        }

        specification_die = found;
    }

    if ( !name )
    {
        return;
    }

    /* Find where it is. That is either one block of memory, or a number of them. */
    if ( ( DW_DLV_OK == dwarf_lowpc ( die, &l, 0 ) ) && ( DW_DLV_OK == dwarf_highpc_b ( die, &h, 0, &formclass, 0 ) ) )
    {
        if ( formclass == DW_FORM_CLASS_CONSTANT )
        {
            h += l;
        }

        single.low = l;
        single.high = h;
        ranges = &single;
        nranges = 1;
    }
    else
    {
        nranges = _dieRanges( c->dbg, die, &ranges );
    }

    for ( unsigned int i = 0; i < nranges; i++ )
    {
        struct symbolFunctionStore *newFunc;
        Dwarf_Unsigned no;

        /* Functions from assembly source can carry the Thumb bit in their address. It is not part of the address. */
        l = ranges[i].low & c->ef->addrMask;
        h = ranges[i].high & c->ef->addrMask;

        /* Something that the linker threw away is left with a start address of zero, which is why zero is not  */
        /* believed. There are targets with code at zero though, so it is believed if the symbol table has the */
        /* same function there. (Functions that are thrown away do not get to be in the symbol table.)         */
        if ( ( h <= l ) || ( ( !l ) && ( !_elfHasFunction( c->ef, 0, name, manglename ) ) ) )
        {
            continue;
        }

        /* A function that only one file can see has no linkage name in the debug information. The symbol table */
        /* has one for it all the same, which is where the full name of it comes from.                         */
        const char *linkname = manglename;

        for ( const struct elfFunc *f = ( ( c->demangle ) && ( !linkname ) ) ? _elfFunctionAt( c->ef, l ) : NULL;
                ( f ) && ( f < &c->ef->f[c->ef->n] ) && ( f->addr == l ) && ( !linkname ); f++ )
        {
            /* It has to be a name for this very function, and it is if the plain name is spelt out in it */
            if ( ( f->name[0] == '_' ) && ( f->name[1] == 'Z' ) && ( strstr( f->name, name ) ) )
            {
                linkname = f->name;
            }
        }

        newFunc = _addFunction( p, name, linkname, c->demangle, l, h - 1 );
        newFunc->isinline  = isinline;
        newFunc->producer  = c->producerN;
        newFunc->filename  = c->filenameN;

        /* Collect the file, line and column that the function starts at. These are with the definition if it has */
        /* them, and otherwise with whatever it is the definition of. The file is the one that the function is   */
        /* written in, which is not the one that was compiled if it came from a header.                         */
        if ( ( _dieNumber( die, DW_AT_decl_file, &no ) ) || ( ( !otherUnit ) && ( _dieNumber( specification_die, DW_AT_decl_file, &no ) ) ) )
        {
            /* Files are numbered from one in a line table up to DWARF4, with zero meaning that there is not one. */
            /* From DWARF5 the number is used as it is. (It is the version of the line table that matters. That   */
            /* is not always the version of the unit it belongs to.)                                              */
            Dwarf_Signed index = ( c->lineVersion >= 5 ) ? ( Dwarf_Signed )no : ( Dwarf_Signed )no - 1;

            if ( ( index >= 0 ) && ( index < c->nsrcfiles ) )
            {
                newFunc->filename = _findOrAddString( c->srcfiles[index], &p->stringTable[PT_FILENAME], &p->tableLen[PT_FILENAME] );
            }
        }

        if ( ( _dieNumber( die, DW_AT_decl_line, &no ) ) || ( _dieNumber( specification_die, DW_AT_decl_line, &no ) ) )
        {
            newFunc->startline = no;
        }

        if ( ( _dieNumber( die, DW_AT_decl_column, &no ) ) || ( _dieNumber( specification_die, DW_AT_decl_column, &no ) ) )
        {
            newFunc->startcol = no;
        }
    }

    if ( ranges != &single )
    {
        free( ranges );
    }
}

// ====================================================================================================

static void _processDie( struct symbol *p, const struct cuContext *c, Dwarf_Die die )

{
    /* Walk the whole of the tree from die downwards. The die itself, its siblings and all of their children */
    /* are visited; functions can be nested inside namespaces, classes and other functions.               */
    Dwarf_Half tag;
    Dwarf_Die child;
    Dwarf_Die cur = die;

    while ( cur )
    {
        Dwarf_Die next = NULL;

        if ( DW_DLV_OK == dwarf_tag( cur, &tag, 0 ) )
        {
            /* Only real functions are collected. Inlined copies (DW_TAG_inlined_subroutine) live inside the address */
            /* range of the function they were inlined into, and an address can only be reported as one function.   */
            if ( tag == DW_TAG_subprogram )
            {
                _processFunctionDie( p, c, cur );
            }
        }

        if ( DW_DLV_OK == dwarf_child( cur, &child, 0 ) )
        {
            _processDie( p, c, child );
            dwarf_dealloc( c->dbg, child, DW_DLA_DIE );
        }

        if ( DW_DLV_OK != dwarf_siblingof_b( c->dbg, cur, IS_INFO, &next, 0 ) )
        {
            next = NULL;
        }

        if ( cur != die )
        {
            dwarf_dealloc( c->dbg, cur, DW_DLA_DIE );
        }

        cur = next;
    }
}

// ====================================================================================================

static bool _isAbsPath( const char *p )

{
    /* Path is absolute if it starts with / or x: where x is in the range A..Z. */
    return (
                       ( p[0] == '/' ) ||
                       ( ( toupper( p[0] ) >= 'A' ) && ( toupper( p[0] ) <= 'Z' ) && ( p[1] == ':' ) )
           );
}

// ====================================================================================================

static char *_joinPaths( const char *p1, const char *p2 )

{
    if ( _isAbsPath( p2 ) )
    {
        return strdup( p2 );
    }
    else
    {
        char *res = ( char * )malloc( strlen( p1 ) + strlen( p2 ) + 2 );
        strcpy( res, p1 );
        strcat( res, "/" );
        strcat( res, p2 );
        return res;
    }
}

// ====================================================================================================

static void _readDwarf( struct symbol *p, const struct elfFuncs *ef, bool demangle )

/* Collect the functions and lines that the debug information has. There may not be any, which is not an error. */

{
    Dwarf_Debug dbg;
    Dwarf_Error err;
    Dwarf_Unsigned cu_header_length = 0;
    Dwarf_Half     version_stamp = 0;
    Dwarf_Off      abbrev_offset = 0;
    Dwarf_Half     address_size = 0;
    Dwarf_Unsigned next_cu_header = 0;
    Dwarf_Die      cu_die = NULL;

    Dwarf_Half dw_length_size = 0;
    Dwarf_Half dw_extension_size = 0;
    Dwarf_Sig8 dw_type_signature;
    Dwarf_Unsigned dw_typeoffset = 0;
    Dwarf_Half dw_header_cu_type = DW_UT_compile;

    if ( 0 != dwarf_init_b( p->fd, DW_GROUPNUMBER_ANY, NULL, NULL, &dbg, &err ) )
    {
        return;
    }

    struct Dwarf_Printf_Callback_Info_s print_setup =
    {
        .dp_user_pointer = p,
        .dp_fptr = &_dwarf_print,
        .dp_buffer = _print_buffer,
        .dp_buffer_len = DP_MAX_LINE_LEN,
        .dp_buffer_user_provided = true,
        .dp_reserved = NULL

    };

    dwarf_register_printf_callback( dbg, &print_setup );

    while ( true )
    {
        char *name = NULL;
        char *producer = NULL;
        char *compdir = NULL;
        struct cuContext c = { .dbg = dbg, .ef = ef, .demangle = demangle };

        memset( &dw_type_signature, 0, sizeof( dw_type_signature ) );

        if ( DW_DLV_OK != dwarf_next_cu_header_d( dbg, true, &cu_header_length,
                &version_stamp, &abbrev_offset, &address_size,
                &dw_length_size, &dw_extension_size, &dw_type_signature,
                &dw_typeoffset, &next_cu_header, &dw_header_cu_type, 0 ) )
        {
            break;
        }

        if ( DW_DLV_OK != dwarf_siblingof_b( dbg, NULL, IS_INFO, &cu_die, 0 ) )
        {
            continue;
        }

        if ( DW_DLV_OK != dwarf_diename( cu_die, &name, 0 ) )
        {
            name = NULL;
        }

        if ( DW_DLV_OK != dwarf_die_text( cu_die, DW_AT_producer, &producer, 0 ) )
        {
            producer = NULL;
        }

        if ( DW_DLV_OK != dwarf_die_text( cu_die, DW_AT_comp_dir, &compdir, 0 ) )
        {
            compdir = NULL;
        }

        /* Need to construct the fully qualified filename from the directory + filename */
        char *s = compdir ? _joinPaths( compdir, name ? name : "" ) : strdup( name ? name : "" );
        c.filenameN = _findOrAddString( s, &p->stringTable[PT_FILENAME],  &p->tableLen[PT_FILENAME] );
        free( s );
        c.producerN = _findOrAddString( producer ? producer : "", &p->stringTable[PT_PRODUCER],  &p->tableLen[PT_PRODUCER] );

        /* The files that the functions of this unit can say they were written in, and how those are numbered */
        Dwarf_Small tableCount;
        Dwarf_Line_Context lineContext;

        if ( DW_DLV_OK == dwarf_srclines_b( cu_die, &c.lineVersion, &tableCount, &lineContext, 0 ) )
        {
            dwarf_srclines_dealloc_b( lineContext );

            if ( DW_DLV_OK != dwarf_srcfiles( cu_die, &c.srcfiles, &c.nsrcfiles, 0 ) )
            {
                c.srcfiles = NULL;
                c.nsrcfiles = 0;
            }
        }

        /* Kickoff the process for the DIE and its children to get the functions in this cu */
        const unsigned int had = p->nfunc;
        Dwarf_Addr zeroEnd = 0;

        _processDie( p, &c, cu_die );

        /* ...and the source lines. These need to know about any function that there is at address zero. */
        for ( unsigned int i = had; i < p->nfunc; i++ )
        {
            if ( !p->func[i]->lowaddr )
            {
                zeroEnd = ( Dwarf_Addr )p->func[i]->highaddr + 1;
            }
        }

        _getSourceLines( p, dbg, cu_die, zeroEnd );

        for ( Dwarf_Signed i = 0; i < c.nsrcfiles; i++ )
        {
            dwarf_dealloc( dbg, c.srcfiles[i], DW_DLA_STRING );
        }

        if ( c.srcfiles )
        {
            dwarf_dealloc( dbg, c.srcfiles, DW_DLA_LIST );
        }

        dwarf_dealloc( dbg, cu_die, DW_DLA_DIE );
    }

    dwarf_finish( dbg );
}

// ====================================================================================================

static void _tidyFunctions( struct symbol *p )

/* Put the functions into address order with no two of them covering the same address, which is what the */
/* search for a function relies on.                                                                      */

{
    unsigned int kept = 0;

    if ( !p->nfunc )
    {
        return;
    }

    qsort( p->func, p->nfunc, sizeof( struct symbolFunctionStore * ), _compareFunc );

    for ( unsigned int i = 0; i < p->nfunc; i++ )
    {
        struct symbolFunctionStore *f = p->func[i];
        struct symbolFunctionStore *prev = kept ? p->func[kept - 1] : NULL;

        if ( ( prev ) && ( f->lowaddr == prev->lowaddr ) )
        {
            /* Two functions in the same place; identical ones that the linker folded together, most likely */
            _freeFunction( f );
            continue;
        }

        if ( ( prev ) && ( f->lowaddr <= prev->highaddr ) )
        {
            prev->highaddr = f->lowaddr - 1;
        }

        p->func[kept++] = f;
    }

    p->nfunc = kept;
}

// ====================================================================================================

static symbolMemaddr _nextFunctionStart( struct symbol *p, unsigned int n, symbolMemaddr addr, symbolMemaddr otherwise )

/* Find where the first of the first n functions that starts after addr does so, or return otherwise if there is not one */

{
    unsigned int lo = 0;
    unsigned int hi = n;

    while ( lo < hi )
    {
        unsigned int mid = lo + ( hi - lo ) / 2;

        if ( p->func[mid]->lowaddr > addr )
        {
            hi = mid;
        }
        else
        {
            lo = mid + 1;
        }
    }

    return ( lo < n ) ? p->func[lo]->lowaddr : otherwise;
}

// ====================================================================================================

static void _addElfFunctions( struct symbol *p, const struct elfFuncs *ef, bool demangle )

/* Fill in, from the ELF symbol table, the functions that the debug information did not have. Nothing that */
/* the debug information did have is changed; these only go into the gaps. Functions that the symbol table */
/* has a size for are believed before the ones that it has no size for, which run as far as whatever is    */
/* next.                                                                                                   */

{
    for ( unsigned int pass = 0; pass < 2; pass++ )
    {
        const unsigned int had = p->nfunc;
        bool any = false;
        symbolMemaddr lastHigh = 0;

        for ( unsigned int i = 0; i < ef->n; i++ )
        {
            const struct elfFunc *c = &ef->f[i];
            struct symbolFunctionStore *f;
            symbolMemaddr high;

            if ( ( ( pass == 0 ) != ( c->size != 0 ) ) || ( ( any ) && ( c->addr <= lastHigh ) ) )
            {
                continue;
            }

            /* Is it already known about? (Only the functions that were there at the start of the pass are searched) */
            if ( ( had ) && ( bsearch( &c->addr, p->func, had, sizeof( struct symbolFunctionStore * ), _matchFunc ) ) )
            {
                continue;
            }

            if ( c->size )
            {
                high = c->addr + c->size - 1;
            }
            else
            {
                /* No size, so it goes on until the next function symbol, or the end of the section */
                unsigned int j = i + 1;

                while ( ( j < ef->n ) && ( ef->f[j].addr == c->addr ) )
                {
                    j++;
                }

                high = ( ( j < ef->n ) && ( ef->f[j].addr - 1 < c->limit ) ) ? ef->f[j].addr - 1 : c->limit;
            }

            /* Whatever it is, it stops where something that is already known starts */
            const symbolMemaddr next = _nextFunctionStart( p, had, c->addr, 0 );

            if ( ( next > c->addr ) && ( next - 1 < high ) )
            {
                high = next - 1;
            }

            f = _addFunction( p, c->name, ( ( c->name[0] == '_' ) && ( c->name[1] == 'Z' ) ) ? c->name : NULL, demangle, c->addr, high );
            f->fromElf = true;
            lastHigh = high;
            any = true;
        }

        if ( any )
        {
            qsort( p->func, p->nfunc, sizeof( struct symbolFunctionStore * ), _compareFunc );
        }
    }
}

// ====================================================================================================

static void _useLabels( struct symbol *p, const struct elfFuncs *el, bool demangle )

/* Make the functions be what the labels in the code say they are, which is what a disassembly listing shows; */
/* everything from a label up to the next one, or the end of the section, goes by the name of that label.     */

{
    while ( p->nfunc )
    {
        _freeFunction( p->func[--p->nfunc] );
    }

    for ( unsigned int i = 0; i < el->n; )
    {
        const struct elfFunc *c = &el->f[i];
        struct symbolFunctionStore *f;
        symbolMemaddr high = c->limit;

        /* Step over any other names for the same place, the first of them is the one to use */
        for ( i++; ( i < el->n ) && ( el->f[i].addr == c->addr ); i++ ) {};

        if ( ( i < el->n ) && ( el->f[i].addr - 1 < high ) )
        {
            high = el->f[i].addr - 1;
        }

        f = _addFunction( p, c->name, ( ( c->name[0] == '_' ) && ( c->name[1] == 'Z' ) ) ? c->name : NULL, demangle, c->addr, high );
        f->fromElf = true;
    }
}

// ====================================================================================================

static bool _buildTables( struct symbol *p, const struct elfFuncs *ef, const struct elfFuncs *el, bool demangle )

/* We have the lines and functions. Clean them up and interlink them so they're useful to applications */

{
    if ( el )
    {
        _useLabels( p, el, demangle );
        _tidyFunctions( p );
    }
    else
    {
        _tidyFunctions( p );
        _addElfFunctions( p, ef, demangle );
    }

    if ( p->nlines )
    {
        /* Sort into address order, just in case they're not ... no gaurantees from the DWARF */
        qsort( p->line, p->nlines, sizeof( struct symbolLineStore * ), _compareLineMem );

        /* Combine addresses in the lines table which have the same memory location...those aren't too useful for us      */
        int nlines = 0;
        struct symbolLineStore **nls = NULL;

        /* Note that i is advanced inside the loop; it always lands on the next line to be kept */
        for ( int i = 0; i < p->nlines; )
        {
            nls = ( struct symbolLineStore ** )realloc( nls, sizeof( struct symbolLineStore * ) * ( nlines + 1 ) );

            if ( !nls )
            {
                genericsExit( -1, "Memory allocation failure" EOL );
            }

            nls[nlines] = p->line[i++];

            /* Roll forward through all lines which have the same start address */
            while ( ( i < p->nlines ) &&
                    ( ( nls[nlines]->filename == p->line[i]->filename ) ) &&
                    ( ( nls[nlines]->lowaddr == p->line[i]->lowaddr ) ) )
            {
                if ( p->line[i]->highaddr > nls[nlines]->highaddr )
                {
                    nls[nlines]->highaddr = p->line[i]->highaddr;
                }

                /* This line needs to be freed in memory 'cos otherwise there is no reference to it anywhere */
                free( p->line[i++] );
            }

            nlines++;
        }

        free( p->line );
        p->line = nls;
        p->nlines = nlines;

        nlines = 0;
        nls = NULL;

        /* Now do the same for lines with the same line number and file */
        /* We can also set the high memory extent for each line here */
        for ( int i = 0; i < p->nlines; )
        {
            nls = ( struct symbolLineStore ** )realloc( nls, sizeof( struct symbolLineStore * ) * ( nlines + 1 ) );

            if ( !nls )
            {
                genericsExit( -1, "Memory allocation failure" EOL );
            }

            nls[nlines] = p->line[i++];

            /* (At this point highaddr is the end of the block of code the line is in, if that is known.) */
            while ( ( i < p->nlines ) &&
                    ( nls[nlines]->startline == p->line[i]->startline ) &&
                    ( nls[nlines]->filename == p->line[i]->filename ) &&
                    ( ( !nls[nlines]->highaddr ) || ( p->line[i]->lowaddr <= nls[nlines]->highaddr + 1 ) ) )
            {
                if ( ( !p->line[i]->highaddr ) || ( p->line[i]->highaddr > nls[nlines]->highaddr ) )
                {
                    nls[nlines]->highaddr = p->line[i]->highaddr;
                }

                free( p->line[i++] );
            }

            /* This line extends up to the start of the next one that is kept, or to the end of the block of code */
            /* it is in if that comes first.                                                                      */
            if ( ( i < p->nlines ) && ( ( !nls[nlines]->highaddr ) || ( p->line[i]->lowaddr - 1 < nls[nlines]->highaddr ) ) )
            {
                nls[nlines]->highaddr = p->line[i]->lowaddr - 1;
            }
            else if ( !nls[nlines]->highaddr )
            {
                /* Nothing to say where it ends, so it gets one instruction */
                nls[nlines]->highaddr = nls[nlines]->lowaddr + 1;
            }

            nlines++;
        }

        free( p->line );
        p->line = nls;
        p->nlines = nlines;

        /* Allocate lines to functions ... these will be in address order 'cos the lines already are */
        for ( int i = 0; i < p->nlines; i++ )
        {
            struct symbolFunctionStore *f = symbolFunctionAt( p, p->line[i]->lowaddr );
            p->line[i]->function = f;
            p->line[i]->isinline = false;

            if ( f )
            {
                f->line = ( struct symbolLineStore ** )realloc( f->line, sizeof( struct symbolLineStore * ) * ( f->nlines + 1 ) );
                f->line[f->nlines] = p->line[i];
                f->nlines++;
            }
        }
    }

    /* An image with no functions to be found in it at all is no use to anyone */
    return ( p->nfunc != 0 );
}

// ====================================================================================================

static bool _loadSource( struct symbol *p )

{
    char *r;
    size_t l;

    /* We need to aqquire source code for all of the files that we have an entry in the stringtable, so let's start by making room */
    p->source = ( struct symbolSourcecodeStore ** )calloc( 1, sizeof( struct symbolSourcecodeStore * )*p->tableLen[PT_FILENAME] );

    for ( int i = 0; i < p->tableLen[PT_FILENAME]; i++ )
    {
        r = readsourcefile( p->stringTable[PT_FILENAME][i], &l );

        /* Create an entry for this file. It will remain zero (NULL) if there are no lines in it, because r was NULL */
        struct symbolSourcecodeStore *store = p->source[i] = ( struct symbolSourcecodeStore * )calloc( 1, sizeof( struct symbolSourcecodeStore ) );

        /* The text is all in the one block, which is kept hold of so that it can be given back */
        store->text = r;

        /* Lines in sio.c are demarked by \n, \r or \0 ... so we just need to find the indicies to one after each of those */
        while ( l )
        {
            /* Add this line to the storage. */
            store->linetext = ( char ** )realloc( store->linetext, sizeof( char * ) * ( store->nlines + 1 ) );
            store->linetext[store->nlines++] = r;

            /* Spin forwards for next newline or eof */
            while ( ( --l > 0 ) && ( *r++ != '\n' ) ) {};

            if ( l )
            {
                /* Back up to newline and replace it with \0 */
                r--;
                *r++ = '\0';
            }
        }
    }

    return true;
}

// ====================================================================================================

static bool _sameFile( const struct stat *a, const struct stat *b )

/* Is this the same file, with the same contents, as far as can be told without reading it? */

{
    return ( ( a->st_size == b->st_size ) &&
#ifdef OSX
             ( !memcmp( &a->st_mtimespec, &b->st_mtimespec, sizeof( struct timespec ) ) ) &&
             ( !memcmp( &a->st_ctimespec, &b->st_ctimespec, sizeof( struct timespec ) ) ) &&
             ( a->st_ino == b->st_ino ) && ( a->st_dev == b->st_dev )
#elif defined(WIN32)
             ( a->st_mtime == b->st_mtime ) &&
             ( a->st_ctime == b->st_ctime )
#else
             ( a->st_mtim.tv_sec == b->st_mtim.tv_sec ) && ( a->st_mtim.tv_nsec == b->st_mtim.tv_nsec ) &&
             ( a->st_ctim.tv_sec == b->st_ctim.tv_sec ) && ( a->st_ctim.tv_nsec == b->st_ctim.tv_nsec ) &&
             ( a->st_ino == b->st_ino ) && ( a->st_dev == b->st_dev )
#endif
           );
}

// ====================================================================================================
// ====================================================================================================
// ====================================================================================================
// Publically available routines
// ====================================================================================================
// ====================================================================================================
// ====================================================================================================

const char *symbolSource( struct symbol *p, unsigned int fileNumber, unsigned int lineNumber )

/* Return pointer to source code for specified line in file index */

{
    assert( p );

    if ( ( fileNumber < p->tableLen[PT_FILENAME] ) && p->source && ( lineNumber < p->source[fileNumber]->nlines ) )
    {
        return ( const char * )p->source[fileNumber]->linetext[lineNumber];
    }
    else
    {
        return NULL;
    }
}
// ====================================================================================================

struct symbolFunctionStore *symbolFunctionAt( struct symbol *p, symbolMemaddr addr )

/* Return function that encloses specified address, or NULL */

{
    assert( p );
    struct symbolFunctionStore **fp = ( struct symbolFunctionStore ** )bsearch( &addr, p->func, p->nfunc, sizeof( struct symbolFunctionStore * ), _matchFunc );

    return fp ? *fp : NULL;
}

// ====================================================================================================

struct symbolFunctionStore *symbolFunctionIndex( struct symbol *p, unsigned int index )

/* Get indexed function, or NULL if out of range */

{
    assert( p );
    return ( index < p->nfunc ) ? p->func[index] : NULL;
}

// ====================================================================================================
struct symbolLineStore *symbolLineIndex( struct symbol *p, unsigned int index )

/* Get indexed line, or NULL if out of range */

{
    assert( p );
    return ( index < p->nlines ) ? p->line[index] : NULL;
}
// ====================================================================================================

struct symbolLineStore *symbolFunctionLineIndex( struct symbolFunctionStore *f, unsigned int index )

/* Get indexed line with distinct memory address covered by function */

{
    assert( f );
    return ( index < f->nlines ) ? f->line[index] : NULL;
}
// ====================================================================================================

struct symbolLineStore *symbolLineAt( struct symbol *p, symbolMemaddr addr )

/* Return line covered by specified memory address, or NULL */

{
    assert( p );

    /* An image with no debug information has no lines, and no table of them to search */
    if ( !p->nlines )
    {
        return NULL;
    }

    struct symbolLineStore **l = ( struct symbolLineStore ** )bsearch( &addr, p->line, p->nlines, sizeof( struct symbolLineStore * ), _matchLine );
    return l ? *l : NULL;
}

// ====================================================================================================

const char *symbolGetProducer( struct symbol *p, unsigned int index )

/* Get command line that produced this code */

{
    assert( p );
    return ( index < p->tableLen[PT_PRODUCER] ) ? p->stringTable[PT_PRODUCER][index] : NULL;
}

// ====================================================================================================

const char *symbolGetFilename( struct symbol *p, unsigned int index )

/* Get filename string for specified index, less whatever was to be stripped from the front of it */

{
    assert( p );

    if ( index >= p->tableLen[PT_FILENAME] )
    {
        return NULL;
    }

    const char *f = p->stringTable[PT_FILENAME][index];

    if ( p->deleteMaterial )
    {
        const size_t l = strlen( p->deleteMaterial );

        /* If we can't delete everything then don't delete anything */
        if ( !strncmp( f, p->deleteMaterial, l ) )
        {
            f += l;
        }
    }

    return f;
}

// ====================================================================================================

symbolMemptr symbolCodeAt( struct symbol *p, symbolMemaddr addr, unsigned int *len )

/* Get pointer to memory at specified address...can move backwards and forwards through the region */

{
    assert( p );
    int i;

    if ( !p->nsect_mem )
    {
        return NULL;
    }

    /* A speedup in case we're looking in the same region as previously */
    if ( ( p->cachedSearchIndex != -1 ) &&
            ( p->mem[p->cachedSearchIndex].start < addr ) &&
            ( addr - p->mem[p->cachedSearchIndex].start < p->mem[p->cachedSearchIndex].len ) )
    {
        if ( len )
        {
            *len = p->mem[p->cachedSearchIndex].len - ( addr - p->mem[p->cachedSearchIndex].start );
        }

        return &( p->mem[p->cachedSearchIndex].data[addr - p->mem[p->cachedSearchIndex].start] );
    }

    /* Search backwards for candidate section for memory to be in. This could be       */
    /* slightly more efficient as a binary search, but setup would offset any benefits */
    for ( i = p->nsect_mem - 1; i && p->mem[i].start > addr; i-- );

    /* Are we within this code? */
    if ( ( addr >= p->mem[i].start ) && ( addr - p->mem[i].start < p->mem[i].len ) )
    {
        p->cachedSearchIndex = i;

        if ( len )
        {
            *len = p->mem[i].len - ( addr - p->mem[i].start );
        }

        return &( p->mem[i].data[addr - p->mem[i].start] );
    }
    else
    {
        p->cachedSearchIndex = -1;
        return NULL;
    }
}

// ====================================================================================================

void symbolDelete( struct symbol *p )

/* Delete symbol set */

{
    if ( !p )
    {
        return;
    }

    /* We are done with any elf that might still be open */
    if ( p->fd >= 0 )
    {
        close( p->fd );
    }

    /* Close the disassembler if it's in use */
    if ( p->disassemblerClose )
    {
        p->disassemblerClose( p );
    }

    for ( unsigned int i = 0; i < p->nsect_mem; i++ )
    {
        free( p->mem[i].name );
        free( p->mem[i].data );
    }

    free( p->mem );

    while ( p->nfunc )
    {
        /* This takes the name, and the cross-references to the source code lines, with it */
        _freeFunction( p->func[--p->nfunc] );
    }

    free( p->func );

    /* Remove any source code we might be holding. This is done before the string tables go, because the */
    /* number of files is the length of one of those.                                                    */
    if ( p->source )
    {
        for ( unsigned int i = 0; i < p->tableLen[PT_FILENAME]; i++ )
        {
            if ( p->source[i] )
            {
                free( p->source[i]->text );
                free( p->source[i]->linetext );
                free( p->source[i] );
            }
        }

        free( p->source );
    }

    /* Flush the string tables */
    for ( enum symbolTables pt = 0; pt < PT_NUMTABLES; pt++ )
    {
        while ( p->tableLen[pt] )
        {
            free( p->stringTable[pt][--p->tableLen[pt]] );
        }

        free( p->stringTable[pt] );
    }

    /* Flush the source code line records */
    for ( unsigned int i = 0; i < p->nlines; i++ )
    {
        free( p->line[i] );
    }

    free( p->line );
    free( p->filename );
    free( p->deleteMaterial );
    free( p );
}

// ====================================================================================================

bool symbolCanDemangle( void )

/* Can C++ names be demangled by this build? */

{
#ifdef HAVE_CXA_DEMANGLE
    return true;
#else
    return false;
#endif
}

// ====================================================================================================

bool symbolSetValid( struct symbol *p )

/* Check if current symbols are valid. True if we've read them and the file we read them from is still */
/* the same one, of the same size, and has not been written to since.                                  */

{
    struct stat now;

    if ( ( !p ) || ( !p->filename ) || ( 0 != stat( p->filename, &now ) ) )
    {
        return false;
    }

    return _sameFile( &p->st, &now );
}

// ====================================================================================================

struct symbol *symbolAcquireWith( const char *filename, const struct symbolOptions *options )

/* Collect symbol set as directed by the options */

{
    struct elfFuncs ef = { 0 };
    struct elfFuncs labels = { 0 };
    struct elfFuncs *el = options->labels ? &labels : NULL;
    struct symbol *p = ( struct symbol * )calloc( 1, sizeof( struct symbol ) );
    bool ok;

    MEMCHECK( p, NULL );

    /* O_BINARY Only needed on platforms that differentiate between binary and text files */
#ifndef O_BINARY

    if ( ( p->fd = open( filename, O_RDONLY, 0 ) ) < 0 )
#else
    if ( ( p->fd = open( filename, O_RDONLY | O_BINARY, 0 ) ) < 0 )
#endif
    {
        free( p );
        return NULL;
    }

    /* Note how the file looks now, so that any change to it later can be spotted */
    if ( 0 != fstat( p->fd, &p->st ) )
    {
        close( p->fd );
        free( p );
        return NULL;
    }

    p->filename = strdup( filename );
    p->deleteMaterial = ( ( options->deleteMaterial ) && ( *options->deleteMaterial ) ) ? strdup( options->deleteMaterial ) : NULL;
    p->cachedSearchIndex = -1;

    /* Add an empty string to each string table, so the 0th element is the empty string in all cases */
    for ( enum symbolTables pt = 0; pt < PT_NUMTABLES; pt++ )
    {
        _findOrAddString( "", &p->stringTable[pt],  &p->tableLen[pt] );
    }

    /* Load the memory image if this was requested, and the functions that the ELF has...if it fails then we fail */
    ok = _readElf( p, options->loadmem, &ef, el );

    if ( ok )
    {
        /* Load the functions and source code line mappings */
        _readDwarf( p, &ef, options->demangle );
        ok = _buildTables( p, &ef, el, options->demangle );
    }

    /* ...finally, the source code if requested */
    if ( ( ok ) && ( options->loadsource ) )
    {
        ok = _loadSource( p );
    }

    while ( ef.n )
    {
        free( ef.f[--ef.n].name );
    }

    free( ef.f );

    while ( labels.n )
    {
        free( labels.f[--labels.n].name );
    }

    free( labels.f );

    /* The file is not needed any more, and holding onto it gets in the way of whatever wants to replace it */
    close( p->fd );
    p->fd = -1;

    if ( !ok )
    {
        symbolDelete( p );
        return NULL;
    }

    return p;
}

// ====================================================================================================

struct symbol *symbolAcquire( const char *filename, bool loadmem, bool loadsource )

/* Collect symbol set with specified components */

{
    const struct symbolOptions options = { .loadmem = loadmem, .loadsource = loadsource };

    return symbolAcquireWith( filename, &options );
}

// ====================================================================================================
