/* Loader test image: this file is compiled without debug information, so the only place that these */
/* functions can be found is the ELF symbol table.                                                  */

extern int first( int v );
extern int second( int v );
extern int bare_sized( int v );
extern int bare_unsized( int v );
extern int _ZN6hidden4workEi( int v );

volatile int sunk;

int sink( int v )
{
    sunk += v;
    return sunk;
}

static int quiet( int v )
{
    return sink( v ) + 5;
}

int _ZN6hidden4workEi( int v )
{
    return sink( v ) + 6;
}

int main( void )
{
    return first( 1 ) + second( 2 ) + quiet( 3 ) + bare_sized( 4 ) + bare_unsized( 5 ) + _ZN6hidden4workEi( 6 );
}
