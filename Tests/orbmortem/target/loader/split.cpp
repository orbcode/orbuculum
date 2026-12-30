/* Loader test image: a function that the compiler puts in two places, by moving the part that is not */
/* expected to run (the throw) out of the way. This one is built for the host; see Makefile. Nothing  */
/* that a throw needs is linked in, which is fine, because it is never run.                           */

volatile int sunk;

__attribute__( ( noinline ) ) int sink( int v )
{
    sunk += v;
    return sunk;
}

__attribute__( ( noinline ) ) int split( int a, int *b )
{
    int r = 0;

    for ( int i = 0; i < a; i++ )
    {
        if ( b[i] == 7 )
        {
            throw a;
        }

        r += sink( b[i] );
    }

    return r;
}

extern "C" void _start( void )
{
    int v[2] = { 1, 2 };

    for ( ;; )
    {
        split( 2, v );
    }
}
