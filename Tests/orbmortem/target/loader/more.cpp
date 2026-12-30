/* Loader test image: the second file, with its own helper() */
#include "shapes.h"

static int helper( int v )
{
    return sink( v + 2 ) * 3;
}

namespace
{
int hidden( int v )
{
    return sink( v ) - 1;
}
}

int second( int v )
{
    geometry::Shape s( v );
    return helper( v ) + hidden( v ) + s.perimeter( v ) + geometry::measure( s );
}
