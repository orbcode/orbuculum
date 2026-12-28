/* Minimal startup for the orbmortem flow test image. No vendor headers needed. */

#include "flowtest.h"

extern uint32_t _estack, _sbss, _ebss;

void Reset_Handler( void );
void Default_Handler( void );
void SVC_Handler( void );
void PendSV_Handler( void );
void SysTick_Handler( void );
void NMI_Handler( void );
void HardFault_Handler( void );
void MemManage_Handler( void );
void BusFault_Handler( void );
void UsageFault_Handler( void );
void IrqMid_Handler( void );
void IrqLow_Handler( void );
void IrqHigh_Handler( void );
void CtxSw_Handler( void );

__attribute__( ( section( ".vectors" ), used ) )
void ( *const vectors[] )( void ) =
{
    ( void ( * )( void ) ) &_estack,
    Reset_Handler,
    NMI_Handler,
    HardFault_Handler,
    MemManage_Handler,
    BusFault_Handler,
    UsageFault_Handler,
    0, 0, 0, 0,
    SVC_Handler,
    Default_Handler,                /* Debug Monitor */
    0,
    PendSV_Handler,
    SysTick_Handler,
    [16 ... 16 + NUM_IRQS - 1] = Default_Handler,
    [16 + IRQ_MID] = IrqMid_Handler,
    [16 + IRQ_LOW] = IrqLow_Handler,
    [16 + IRQ_CTXSW] = CtxSw_Handler,
    [16 + IRQ_HIGH] = IrqHigh_Handler
};

NOINSTR void Default_Handler( void )
{
    while ( 1 ) {}
}

NOINSTR void flowtest_done( void )
{
    while ( 1 ) {}
}

NOINSTR void Reset_Handler( void )
{
    /* Whatever was running before us is of no interest, take over the vectors */
    *( volatile uint32_t * )0xE000ED08 = ( uint32_t )vectors;

    for ( uint32_t *p = &_sbss; p < &_ebss; p++ )
    {
        *p = 0;
    }

    /* (bss is clear, so the call log is empty at this point) */
    main();
    flowtest_done();
}
