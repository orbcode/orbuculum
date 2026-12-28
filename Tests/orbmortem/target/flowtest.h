#ifndef _FLOWTEST_H_
#define _FLOWTEST_H_

#include <stdint.h>

#define NOINSTR __attribute__((no_instrument_function))

/* Markers, called from C and assembly to leave evidence of the path taken in the call log */
void m0( void );
void m1( void );
void m2( void );
void m3( void );
void m4( void );
void m5( void );
void m6( void );
void m7( void );

/* Assembly flow cases (asmflow.S) */
uint32_t asm_cbz( uint32_t v );
uint32_t asm_it( uint32_t v );
void asm_condret( uint32_t v );
void asm_tailcall( void );
void asm_ldrpc( void );
void asm_movpc( void );
void asm_popmulti( void );
void asm_blxreg( void ( *fn )( void ) );
void asm_bxreg( void );
void asm_tbb( uint32_t v );
void asm_tbh( uint32_t v );
void asm_isb( void );
void asm_longrun( void );
void asm_wide( uint32_t v );

/* Assembly flow cases (asmforms.S) */
uint32_t asm_bcc( uint32_t flags );
void asm_far( void );
void asm_addpc( uint32_t v );
void asm_popw( void );
void asm_ldm( void );
void asm_ldmdb( void );
void asm_ldrforms( void );
void asm_tbreg( uint32_t v );
void asm_hints( void );
void asm_wfiw( void );
void asm_itbr( uint32_t v );
void asm_longsvc( void );
void asm_nonlocal( void );
void asm_manualcall( void );
void asm_anon( void );
void asm_udf( void );
void asm_threads( uint32_t *stackA, uint32_t *stackB );

/* Number of external interrupt vectors provided */
#define NUM_IRQS (48)

/* External interrupts used; any that the device implements will do, nothing ever asserts them */
#define IRQ_MID   (3)
#define IRQ_LOW   (5)
#define IRQ_CTXSW (6)
#define IRQ_HIGH  (40)

void faultFix( uint32_t *frame );

/* Completion point, the capture script puts a breakpoint here */
void flowtest_done( void );

int main( void );

#endif
