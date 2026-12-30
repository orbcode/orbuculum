/* Loader test image: code that starts at address zero, and a function that is thrown away at link time. */
/* What is left of the debug information for the latter says that it is at address zero too.           */

volatile int sunk;

__attribute__( ( section( ".first" ) ) ) int at_zero( int v )
{
    sunk += v;
    return sunk;
}

int discarded( int v )
{
    return at_zero( v ) * 12345;
}

int kept( int v )
{
    return at_zero( v ) + 1;
}

int main( void )
{
    return kept( 2 );
}
