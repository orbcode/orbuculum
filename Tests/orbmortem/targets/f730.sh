# STM32F730 (Cortex-M7, ETMv4), four bit parallel trace port, through an ORBTrace mini.
#
# A target profile provides (anything given in the environment wins, see the top of hwtest.sh);
#   TARGET_DESC          what it is, for the log
#   MAKE_ARGS            arguments for the build of the flow test image (target/Makefile); where its RAM is, and the core
#   DATA_PREFIX          name that the reference captures for this target go by in data/
#   EXPECT_ID            what the target must say it is; <register>=<value> pairs, registers as printed by family_gdb_ident
#                        plus CPUID. If it says anything else then this is the wrong profile for what is connected.
#                        A value can be followed by /<mask> if only some of it matters (the revision of the core does not).
#   VARIANTS             what is run if nothing is asked for; family configurations, 'w<n>' and 'live'
#   UPDATE_VARIANTS      the ones kept in data/ for the offline tests
#   TRACE_WIDTH          trace port width normally used
#   target_trace_setup   writes the gdb command (from Support/gdbtrace.init) that enables a trace port of the width given
#   target_probe_args    writes the arguments for orbtrace that set the probe up for that width
#   target_gdb_prepare   (optional) writes gdb commands for anything else that the part needs before the image is run
# and reads in the trace protocol family that it uses.

. "$HERE/targets/etm4.sh"

TARGET_DESC="STM32F730, Cortex-M7 with ETMv4"
MAKE_ARGS=${MAKE_ARGS:-CPU=cortex-m7 RAM_ORIGIN=0x20000000}
DATA_PREFIX=flowtest
EXPECT_ID="CPUID=0x411fc270/0xff0ffff0 TRCIDR0=0x080006e1 TRCIDR1=0x4100f401 TRCIDR2=0x00000004 TRCIDR3=0x07090004 TRCIDR8=0x00000001"
VARIANTS="bb0 bb1 rs0 cc w2 w1 live"
UPDATE_VARIANTS="bb0 bb1 rs0 cc"
TRACE_WIDTH=4

target_trace_setup()
{
    echo "enableSTM32TRACE $1 2"
}

target_probe_args()
{
    echo "-T $1"
}
