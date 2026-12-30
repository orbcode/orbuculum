/* SPDX-License-Identifier: BSD-3-Clause */

/*
 * Disassembly and classification of the instructions in an image
 * ==============================================================
 *
 * This is the part of the loader (loadelf.c) that needs a disassembler library. It is kept apart from the rest
 * so that something which only wants functions and source lines does not have to have one.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <capstone.h>

#include "loadelf.h"
#include "generics.h"

// ====================================================================================================

static void _disassemblerClose( struct symbol *p )

/* Get rid of the disassembler. This is called when the symbols that it belongs to are deleted. */

{
    if ( p->disassembler )
    {
        cs_close( ( csh * )p->disassembler );
        free( p->disassembler );
        p->disassembler = NULL;
    }
}

// ====================================================================================================

char *symbolDisassembleLine( struct symbol *p, enum instructionClass *ic, symbolMemaddr addr, symbolMemaddr *newaddr )

/* Return assembly code representing this line */

{
    cs_insn *insn;
    size_t count;
    static char op[255];

    if ( newaddr )
    {
        *newaddr = NO_ADDRESS;
    }

    *ic = 0;

    if ( !p->disassembler )
    {
        /* Disassembler isn't initialised yet */
        csh *h = ( csh * )calloc( 1, sizeof( csh ) );

        if ( ( !h ) || ( cs_open( CS_ARCH_ARM, CS_MODE_THUMB + CS_MODE_LITTLE_ENDIAN + CS_MODE_MCLASS, h ) != CS_ERR_OK ) )
        {
            free( h );
            return NULL;
        }

        cs_option( *h, CS_OPT_DETAIL, CS_OPT_ON );
        p->disassembler = h;
        p->disassemblerClose = _disassemblerClose;
    }

    const csh caphandle = *( csh * )p->disassembler;

    unsigned int avail = 0;
    symbolMemptr m = symbolCodeAt( p, addr, &avail );

    if ( ( !m ) || ( avail < 2 ) )
    {
        /* If we don't have memory then we can't decode */
        return NULL;
    }

    /* The length of a Thumb instruction is given by its first halfword, whatever the disassembler makes of it */
    uint16_t hw1 = m[0] | ( m[1] << 8 );
    bool is4Byte = ( ( hw1 & 0xe000 ) == 0xe000 ) && ( ( hw1 & 0x1800 ) != 0 );
    uint16_t hw2 = ( is4Byte && ( avail >= 4 ) ) ? ( m[2] | ( m[3] << 8 ) ) : 0;

    *ic = is4Byte ? LE_IC_4BYTE : LE_IC_NONE;

    if ( is4Byte && ( avail < 4 ) )
    {
        /* Instruction runs off the end of the memory we hold */
        sprintf( op, "No disassembly" );
        return op;
    }

    count = cs_disasm( caphandle, m, is4Byte ? 4 : 2, addr, 1, &insn );

    if ( count > 0 )
    {
        /* Characterise the instruction using rules from F1.3 of ARM IHI0064H.a */
        cs_arm *arm = &insn->detail->arm;
        bool pcIsDest = ( arm->op_count > 0 ) && ( arm->operands[0].type == ARM_OP_REG ) && ( arm->operands[0].reg == ARM_REG_PC );
        bool pcInList = false;

        for ( int n = 0; n < arm->op_count; n++ )
        {
            if ( ( arm->operands[n].type == ARM_OP_REG ) && ( arm->operands[n].reg == ARM_REG_PC ) )
            {
                pcInList = true;
            }
        }

        /* Wait for interrupt/event are identified from their encoding; they are hints as far as the disassembler goes */
        bool isWFx = ( ( !is4Byte ) && ( ( hw1 == 0xbf20 ) || ( hw1 == 0xbf30 ) ) ) ||
                     ( ( is4Byte ) && ( hw1 == 0xf3af ) && ( ( hw2 == 0x8002 ) || ( hw2 == 0x8003 ) ) );

        /* Was it a subroutine call? */
        *ic |= ( ( insn->id == ARM_INS_BL ) || ( insn->id == ARM_INS_BLX ) ) ? LE_IC_JUMP | LE_IC_CALL : 0;

        /* Was it a regular call? */
        *ic |= ( ( insn->id == ARM_INS_B )    || ( insn->id == ARM_INS_BX )  || ( insn->id == ARM_INS_ISB ) ||
                 ( insn->id == ARM_INS_TBB )  || ( insn->id == ARM_INS_TBH ) || ( insn->id == ARM_INS_BXJ ) ||
                 ( insn->id == ARM_INS_CBZ )  || ( insn->id == ARM_INS_CBNZ ) ||
                 ( isWFx && p->wfxIsBranch )
               ) ? LE_IC_JUMP : 0;

        /* Data processing with the PC as destination. Only the 16 bit ADD and MOV forms can do this in Thumb. */
        *ic |= ( ( !is4Byte ) && ( ( insn->id == ARM_INS_ADD ) || ( insn->id == ARM_INS_MOV ) ) && pcIsDest ) ? LE_IC_JUMP : 0;

        /* Load multiple with the PC amongst the registers loaded */
        *ic |= ( ( ( insn->id == ARM_INS_LDM ) || ( insn->id == ARM_INS_LDMDB ) || ( insn->id == ARM_INS_POP ) ) && pcInList ) ? LE_IC_JUMP : 0;

        /* Load to the PC */
        *ic |= ( ( insn->id == ARM_INS_LDR ) && pcIsDest ) ? LE_IC_JUMP : 0;

        /* Was it an exception return? */
        *ic |=  ( ( insn->id == ARM_INS_ERET ) ) ? LE_IC_JUMP | LE_IC_IRET : 0;

        /* Was it a return from a subroutine? These are the ways of loading the PC from the stack or from LR, */
        /* and like the waits above they are identified from their encoding;                                 */
        /*     bx lr, mov pc, lr, pop {...,pc}, ldmia sp[!], {...,pc} and ldr pc, [sp], #n                   */
        /* (An exception return looks exactly like one of these. Which it is depends on what is in the PC    */
        /* afterwards, and that is not known here.)                                                          */
        bool isReturn = is4Byte ?
                        ( ( ( ( hw1 == 0xe8bd ) || ( hw1 == 0xe89d ) ) && ( hw2 & 0x8000 ) ) || ( ( hw1 == 0xf85d ) && ( ( hw2 & 0xff00 ) == 0xfb00 ) ) ) :
                        ( ( hw1 == 0x4770 ) || ( hw1 == 0x46f7 ) || ( ( hw1 & 0xff00 ) == 0xbd00 ) );

        *ic |= ( isReturn && ( *ic & LE_IC_JUMP ) ) ? LE_IC_RETURN : 0;


        /* Add text describing instruction */
        if ( *ic & LE_IC_4BYTE )
        {
            sprintf( op, "%8"PRIx64":   %02x%02x %02x%02x   %s %s", insn->address, insn->bytes[1], insn->bytes[0], insn->bytes[3], insn->bytes[2], insn->mnemonic, insn->op_str );
        }
        else
        {
            sprintf( op, "%8"PRIx64":   %02x%02x        %s  %s", insn->address, insn->bytes[1], insn->bytes[0], insn->mnemonic, insn->op_str  );
        }

        /* Check to see if this is a direct branch, in which case the destination is in the immediate operand. */
        /* Immediates on anything else (for example the writeback offset in 'ldr pc, [sp], #4') are not destinations. */
        cs_detail *detail = insn->detail;

        if ( ( insn->id == ARM_INS_B ) || ( insn->id == ARM_INS_BL ) || ( insn->id == ARM_INS_BLX ) ||
                ( insn->id == ARM_INS_CBZ ) || ( insn->id == ARM_INS_CBNZ ) )
        {
            for ( int n = 0; n <  detail->arm.op_count; n++ )
            {
                if ( detail->arm.operands[n].type == ARM_OP_IMM )
                {
                    *ic |= LE_IC_IMMEDIATE;

                    if ( newaddr )
                    {
                        *newaddr = detail->arm.operands[n].imm;
                    }

                    break;
                }
            }
        }
        else if ( ( insn->id == ARM_INS_ISB ) || ( isWFx && p->wfxIsBranch ) )
        {
            /* These are traced as branches, but the destination is always the following instruction */
            *ic |= LE_IC_IMMEDIATE;

            if ( newaddr )
            {
                *newaddr = addr + insn->size;
            }
        }


        /* Add classifications ( for debug ) */
        //if ( *ic )
        //            {
        //                fsprintf ( stderr, &op[strlen( op )], " ; %s%s%s%s",  *ic & LE_IC_JUMP ? "JUMP " : "", *ic & LE_IC_CALL ? "CALL " : "", *ic & LE_IC_IMMEDIATE ? "IMM " : "", *ic & LE_IC_IRET ? "IRET " : "" );
        //            }
    }
    else
    {
        /* Not something the disassembler recognises. Keep the address and length so flow can carry on past it. */
        if ( is4Byte )
        {
            sprintf( op, "%8"PRIx32":   %04x %04x   <undecoded>", ( uint32_t )addr, hw1, hw2 );
        }
        else
        {
            sprintf( op, "%8"PRIx32":   %04x        <undecoded>", ( uint32_t )addr, hw1 );
        }
    }

    if ( count > 0 )
    {
        cs_free( insn, count );
    }

    return op;
}

// ====================================================================================================
