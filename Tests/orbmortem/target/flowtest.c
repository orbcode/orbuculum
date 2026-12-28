/*
 * Flow test image for orbmortem
 * =============================
 *
 * Exercises as many kinds of program flow as practical so that a trace of it makes a
 * demanding test for the trace decoder and for orbmortem's reconstruction of the flow.
 *
 * Everything is built with -finstrument-functions, so every C function entry is recorded
 * in callLog[] by __cyg_profile_func_enter (see asmflow.S). That log is the ground truth
 * the reconstructed trace is checked against; it is read back out by the capture script.
 *
 * Nothing here depends on the device, beyond it being an ARMv7-M core with a SysTick.
 */

#include "flowtest.h"

#define SYST_CSR   (*(volatile uint32_t *)0xE000E010)
#define SYST_RVR   (*(volatile uint32_t *)0xE000E014)
#define SYST_CVR   (*(volatile uint32_t *)0xE000E018)
#define SCB_ICSR   (*(volatile uint32_t *)0xE000ED04)
#define SCB_SHPR2  (*(volatile uint32_t *)0xE000ED1C)
#define SCB_SHPR3  (*(volatile uint32_t *)0xE000ED20)

#define SCB_CCR    (*(volatile uint32_t *)0xE000ED14)
#define SCB_SHCSR  (*(volatile uint32_t *)0xE000ED24)
#define SCB_CFSR   (*(volatile uint32_t *)0xE000ED28)
#define SCB_HFSR   (*(volatile uint32_t *)0xE000ED2C)
#define NVIC_ISER  ((volatile uint32_t *)0xE000E100)
#define NVIC_ISPR  ((volatile uint32_t *)0xE000E200)
#define NVIC_IPR   ((volatile uint8_t *)0xE000E400)

#define ICSR_PENDSVSET (1UL << 28)
#define ICSR_NMIPENDSET (1UL << 31)
#define CCR_DIV_0_TRP  (1UL << 4)
#define SHCSR_FAULTENA (7UL << 16)

/* Somewhere there is nothing, so that both reading it and running it are bus errors */
#ifndef BAD_ADDRESS
    #define BAD_ADDRESS (0x30000000UL)
#endif

#define ENABLE(n) NVIC_ISER[(n) >> 5] = 1UL << ((n) & 31)
#define PEND(n)   NVIC_ISPR[(n) >> 5] = 1UL << ((n) & 31)
#define SYNC()    __asm volatile( "dsb\n isb" )

#define CALL_LOG_MAX (4096)

/* Ground truth; address of each instrumented function, in the order they were entered */
__attribute__( ( section( ".noinit" ) ) ) uint32_t callLog[CALL_LOG_MAX];
volatile uint32_t callLogCount;

volatile uint32_t ticks;
volatile uint32_t pendsvCount;
volatile uint32_t svcCount;
volatile uint32_t sink;
volatile uint32_t divisor = 3;
volatile uint32_t zero;

/* Kept where the compiler cannot see them, or it gets inventive about how the faults are arrived at */
volatile uint32_t badData = BAD_ADDRESS;
volatile uint32_t badCode = BAD_ADDRESS | 1;
volatile uint32_t irqFault;
volatile uint32_t nmiCount;
volatile uint32_t faultCount;

extern const uint16_t ramcode_start[], ramcode_end[];

/* Trace ports have finite bandwidth, and not every ETM can stall the core when it cannot keep up. A few */
/* divides in the tightest loops keep the trace rate down so that the trace does not overflow.          */
#define THROTTLE(x) ((((x) + 0x12345678UL) / divisor / divisor / divisor) & 1)

// ====================================================================================================
// Markers
// ====================================================================================================
void m0( void )
{
    sink += 1;
}
void m1( void )
{
    sink += 2;
}
void m2( void )
{
    sink += 3;
}
void m3( void )
{
    sink += 4;
}
void m4( void )
{
    sink += 5;
}
void m5( void )
{
    sink += 6;
}
void m6( void )
{
    sink += 7;
}
void m7( void )
{
    sink += 8;
}
// ====================================================================================================
// Exception handlers
// ====================================================================================================
void SysTick_Handler( void )
{
    ticks++;

    if ( ticks & 1 )
    {
        /* Leave something to tail-chain into */
        SCB_ICSR = ICSR_PENDSVSET;
    }

    m6();
}
// ====================================================================================================
void PendSV_Handler( void )
{
    pendsvCount++;

    /* Wait long enough that SysTick gets a chance to preempt us */
    for ( volatile uint32_t i = 0; i < 40; i++ )
    {
        if ( i == 20 )
        {
            m7();
        }

        sink += THROTTLE( i );
    }
}
// ====================================================================================================
void SVC_Handler( void )
{
    svcCount++;
    SCB_ICSR = ICSR_PENDSVSET;
    m5();
}
// ====================================================================================================
void NMI_Handler( void )
{
    nmiCount++;
    m7();
}
// ====================================================================================================
void IrqMid_Handler( void )
{
    m0();

    /* Something more urgent, that gets to run straight away */
    PEND( IRQ_HIGH );
    SYNC();
    m1();

    /* ...and something less urgent, that gets chained on when this one is done */
    PEND( IRQ_LOW );
    SYNC();
    m2();
}
// ====================================================================================================
void IrqHigh_Handler( void )
{
    m3();

    if ( irqFault )
    {
        /* A fault from inside an interrupt */
        irqFault = 0;
        asm_udf();
    }

    m4();
}
// ====================================================================================================
void IrqLow_Handler( void )
{
    m5();
}
// ====================================================================================================
NOINSTR void faultFix( uint32_t *frame )

/* Called by the fault handlers to arrange for the return to be to somewhere sensible */

{
    uint32_t pc = frame[6];

    faultCount++;

    if ( ( pc ^ ( uint32_t )faultFix ) >> 24 )
    {
        /* Execution went somewhere it should not have, go back to whoever sent it there */
        frame[6] = frame[5] & ~1UL;
    }
    else
    {
        /* Step over the instruction that faulted */
        uint16_t hw = *( uint16_t * )pc;
        frame[6] = pc + ( ( ( ( hw & 0xe000 ) == 0xe000 ) && ( hw & 0x1800 ) ) ? 4 : 2 );
    }

    SCB_CFSR = SCB_CFSR;
    SCB_HFSR = SCB_HFSR;
}
// ====================================================================================================
// Individual cases
// ====================================================================================================
static uint32_t t_loops( uint32_t n )
{
    uint32_t acc = 0;

    for ( uint32_t i = 0; i < n; i++ )
    {
        for ( uint32_t j = 0; j < i; j++ )
        {
            acc += ( i ^ j ) + THROTTLE( acc );
        }
    }

    uint32_t k = n;

    while ( k )
    {
        acc += k-- + THROTTLE( acc );
    }

    do
    {
        acc ^= k++ + THROTTLE( acc );
    }
    while ( k < n );

    return acc;
}
// ====================================================================================================
static void t_cond( uint32_t v )
{
    if ( v & 1 )
    {
        m0();
    }
    else
    {
        m1();
    }

    if ( ( v & 2 ) && ( v & 4 ) )
    {
        m2();
    }
    else if ( v & 8 )
    {
        m3();
    }

    if ( v > 10 )
    {
        return;
    }

    m4();
}
// ====================================================================================================
static void t_switch( uint32_t v )
{
    /* Dense switch, compiler will normally make a branch table out of this */
    switch ( v )
    {
        case 0:
            m0();
            break;

        case 1:
            m1();
            break;

        case 2:
            m2();
            break;

        case 3:
            m3();
            break;

        case 4:
            m4();
            break;

        case 5:
            m5();
            break;

        case 6:
            m6();
            break;

        case 7:
            m7();
            break;

        default:
            sink++;
            break;
    }
}
// ====================================================================================================
static void t_fnptr( void )
{
    static void ( *const table[] )( void ) = { m3, m1, m4, m1, m5, m2, m6 };

    for ( uint32_t i = 0; i < sizeof( table ) / sizeof( table[0] ); i++ )
    {
        table[i]();
    }
}
// ====================================================================================================
static uint32_t t_recurse( uint32_t depth )
{
    /* Goes deeper than the ETM return stack and than orbmortem's own call stack */
    if ( !depth )
    {
        m0();
        return 1;
    }

    return depth + t_recurse( depth - 1 );
}
// ====================================================================================================
static uint32_t t_odd( uint32_t n );
static uint32_t t_even( uint32_t n )
{
    return n ? t_odd( n - 1 ) : 1;
}
static uint32_t t_odd( uint32_t n )
{
    return n ? t_even( n - 1 ) : 0;
}
// ====================================================================================================
static void t_svc( void )
{
    /* SVC, whose handler pends PendSV, which then runs on the way back out */
    __asm volatile( "svc 0" );
    m1();
    __asm volatile( "svc 1" );
    m2();
}
// ====================================================================================================
static void t_systick( uint32_t period, uint32_t count )
{
    uint32_t target = ticks + count;

    SYST_RVR = period - 1;
    SYST_CVR = 0;
    SYST_CSR = 7;

    /* Keep doing varied things so that the exceptions land in different places */
    while ( ticks < target )
    {
        t_cond( ticks );
        t_switch( ticks & 7 );
        sink += t_loops( 3 );
        asm_cbz( ticks & 1 );
    }

    SYST_CSR = 0;
}
// ====================================================================================================
static void t_wfi( uint32_t period, uint32_t count )
{
    uint32_t target = ticks + count;

    SYST_RVR = period - 1;
    SYST_CVR = 0;
    SYST_CSR = 7;

    while ( ticks < target )
    {
        __asm volatile( "wfi" );
        m3();
        asm_wfiw();
        m4();
    }

    SYST_CSR = 0;
}
// ====================================================================================================
static void t_asm( void )
{
    sink += asm_cbz( 0 );
    sink += asm_cbz( 1 );
    sink += asm_it( 0 );
    sink += asm_it( 5 );
    asm_condret( 0 );
    asm_condret( 1 );
    asm_tailcall();
    asm_ldrpc();
    asm_movpc();
    asm_popmulti();
    asm_blxreg( m4 );
    asm_bxreg();

    for ( uint32_t i = 0; i < 4; i++ )
    {
        asm_tbb( i );
        asm_tbh( i );
    }

    asm_isb();
    asm_longrun();
    asm_wide( 3 );
}
// ====================================================================================================
static void t_forms( void )
{
    /* Every condition code with every combination of flags */
    for ( uint32_t i = 0; i < 16; i++ )
    {
        sink += asm_bcc( i << 28 );
    }

    asm_far();

    for ( uint32_t i = 0; i < 3; i++ )
    {
        asm_addpc( i );
    }

    asm_popw();
    asm_ldm();
    asm_ldmdb();
    asm_ldrforms();
    asm_tbreg( 0 );
    asm_tbreg( 1 );
    asm_hints();

    for ( uint32_t i = 0; i < 8; i++ )
    {
        asm_itbr( i );
    }

    asm_longsvc();
    asm_nonlocal();
    asm_manualcall();
    asm_anon();
}
// ====================================================================================================
static void t_irq( void )
{
    /* Preempted by something more urgent, with something less urgent chained on afterwards */
    PEND( IRQ_MID );
    SYNC();
    m6();

    /* Held off by each of the masks in turn, to be taken when the mask goes away */
    __asm volatile( "cpsid i" );
    PEND( IRQ_LOW );
    SYNC();
    m7();
    __asm volatile( "cpsie i" );
    SYNC();
    m0();

    __asm volatile( "msr basepri, %0" : : "r"( 0x40 ) );
    PEND( IRQ_MID );
    PEND( IRQ_HIGH );
    SYNC();
    m1();
    __asm volatile( "msr basepri, %0" : : "r"( 0 ) );
    SYNC();
    m2();

    __asm volatile( "cpsid f" );
    PEND( IRQ_HIGH );
    SYNC();
    m3();
    __asm volatile( "cpsie f" );
    SYNC();
    m4();

    /* Several at once, they are taken in priority order */
    __asm volatile( "cpsid i" );
    PEND( IRQ_LOW );
    PEND( IRQ_MID );
    PEND( IRQ_HIGH );
    __asm volatile( "cpsie i" );
    SYNC();
    m5();

    SCB_ICSR = ICSR_NMIPENDSET;
    SYNC();
    m6();

    /* A fault three exceptions deep */
    SCB_SHCSR |= SHCSR_FAULTENA;
    irqFault = 1;
    PEND( IRQ_MID );
    SYNC();
    m7();
    SCB_SHCSR &= ~SHCSR_FAULTENA;
}
// ====================================================================================================
static void t_fault( void )
{
    /* Each fault with its own handler... */
    SCB_CCR |= CCR_DIV_0_TRP;
    SCB_SHCSR |= SHCSR_FAULTENA;

    asm_udf();
    m4();
    sink += 100 / zero;
    m5();
    sink += *( volatile uint32_t * )badData;
    m6();
    ( ( void ( * )( void ) )badCode )();
    m7();

    /* ...and then with them all escalating to HardFault */
    SCB_SHCSR &= ~SHCSR_FAULTENA;

    asm_udf();
    m4();
    sink += 100 / zero;
    m5();
    sink += *( volatile uint32_t * )badData;
    m6();
    ( ( void ( * )( void ) )badCode )();
    m7();

    /* With the trap off a divide by zero is not a fault at all */
    SCB_CCR &= ~CCR_DIV_0_TRP;
    sink += 100 / zero;
}
// ====================================================================================================
static void t_threads( void )
{
    static uint32_t stackA[128], stackB[128];

    SCB_SHCSR |= SHCSR_FAULTENA;
    asm_threads( &stackA[128], &stackB[128] );
    SCB_SHCSR &= ~SHCSR_FAULTENA;
}
// ====================================================================================================
static void t_stress( uint32_t period, uint32_t count )
{
    /* Everything, with exceptions landing in the middle of it at arbitrary points */
    uint32_t target = ticks + count;

    SYST_RVR = period - 1;
    SYST_CVR = 0;
    SYST_CSR = 7;

    while ( ticks < target )
    {
        t_forms();
        t_asm();

        if ( ticks & 2 )
        {
            PEND( IRQ_MID );
        }

        t_threads();
        sink += t_recurse( 18 );
    }

    SYST_CSR = 0;
}
// ====================================================================================================
static void t_ramcode( void )
{
    /* Code that is not in the image at all. There is no following this, but it has to be survived. */
    static uint16_t buffer[32];

    for ( uint32_t i = 0; i < ( uint32_t )( ramcode_end - ramcode_start ); i++ )
    {
        buffer[i] = ramcode_start[i];
    }

    SYNC();
    ( ( void ( * )( void ( * )( void ) ) )( ( uint32_t )buffer | 1 ) )( m5 );
    m6();
}
// ====================================================================================================
int main( void )
{
    /* SysTick can preempt SVC, which can preempt PendSV */
    SCB_SHPR2 = 0x80UL << 24;
    SCB_SHPR3 = ( 0x40UL << 24 ) | ( 0xFFUL << 16 );

    /* Software pended interrupts, either side of those in priority */
    NVIC_IPR[IRQ_HIGH] = 0x20;
    NVIC_IPR[IRQ_MID] = 0x60;
    NVIC_IPR[IRQ_LOW] = 0xC0;
    NVIC_IPR[IRQ_CTXSW] = 0xF0;
    ENABLE( IRQ_HIGH );
    ENABLE( IRQ_MID );
    ENABLE( IRQ_LOW );
    ENABLE( IRQ_CTXSW );

    sink += t_loops( 6 );

    for ( uint32_t i = 0; i < 16; i++ )
    {
        t_cond( i );
    }

    for ( uint32_t i = 0; i < 9; i++ )
    {
        t_switch( i );
    }

    t_fnptr();
    sink += t_recurse( 24 );
    sink += t_even( 9 );
    t_asm();
    t_svc();
    t_forms();
    t_irq();
    t_fault();
    t_threads();

    /* From here on what happens depends on when the interrupts arrive... */
    t_systick( 3000, 12 );
    t_wfi( 20000, 3 );
    t_stress( 5000, 12 );

    /* ...and from here on it does not again */
    t_asm();
    t_forms();
    t_irq();
    t_fault();
    t_threads();
    sink += t_recurse( 5 );
    t_ramcode();

    return 0;
}
// ====================================================================================================
