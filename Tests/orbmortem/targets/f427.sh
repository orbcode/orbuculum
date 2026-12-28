# STM32F427 (Cortex-M4, ETMv3.5), four bit parallel trace port, through an ORBTrace mini.
# See targets/f730.sh for what a target profile has to provide.

. "$HERE/targets/etm35.sh"

TARGET_DESC="STM32F427, Cortex-M4 with ETMv3.5"
# On this part 0x30000000 is the RAM at 0x20000000 over again, so it takes somewhere else to get a bus fault
MAKE_ARGS=${MAKE_ARGS:-CPU=cortex-m4 RAM_ORIGIN=0x20000000 BAD_ADDRESS=0x18000000}
DATA_PREFIX=flowtest_f427
EXPECT_ID="CPUID=0x410fc240/0xff0ffff0"
VARIANTS="bb0 bb1 w2 w1 live"
UPDATE_VARIANTS="bb0 bb1"
TRACE_WIDTH=4

target_trace_setup()
{
    echo "enableSTM32TRACE $1 2"
}

target_probe_args()
{
    echo "-T $1"
}

# The image sleeps (wfi, wfe). Unless told otherwise this part takes the clock away from the debug logic when the
# core does, and the debugger loses the target. DBGMCU_CR; DBG_SLEEP, DBG_STOP, DBG_STANDBY.
target_gdb_prepare()
{
    echo "set *(unsigned int*)0xE0042004 |= 7"
}

# How long this Cortex-M4 is seen to take to act on an exception, for the emulation that the trace is compared with;
# it executes one more instruction after one that pends an exception (two, if that was a 16 bit instruction), and one
# more after one that unmasks an exception that is pending.
SIM_ARGS="--pend-latency 1 --pend-latency-narrow 2 --unmask-latency 1"
