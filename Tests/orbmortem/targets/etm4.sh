# What hwtest.sh needs to know about an ETMv4 trace source. Sourced by the profile of a target that has one.
#
# A trace protocol family provides;
#   TRACE_PROTO          what orbmortem is to be told the trace is (-P)
#   FAMILY_VARIANTS      the trace source configurations that can be run, in the order to run them
#   FAMILY_REFERENCE     1 if the reference decoder (tools/ocsdflow.c) can decode this protocol
#   family_variant       sets, for the configuration named;
#                           BB         argument for startETM (Support/gdbtrace.init); 1 for branch broadcast
#                           OVERFLOWS  trace overflows to tolerate
#                           CYCLES     fewest cycle counts that must be reported
#   family_gdb_ident     writes gdb commands that print 'IDENT <register>=<value>' for every register that says what
#                        the trace source is. The target is halted and Support/gdbtrace.init has been read.
#   family_gdb_tweak     writes the definition of a gdb command 'etmtweak', run after every startETM, that makes
#                        whatever changes the configuration named needs that startETM has no option for
#   family_ident         called with the identification in ID_<register> variables; sets SPEC_DEPTH if it is not set

TRACE_PROTO=${TRACE_PROTO:-ETM4}
FAMILY_VARIANTS="bb0 bb1 rs0 cc"
FAMILY_REFERENCE=1

family_variant()
{
    BB=0
    OVERFLOWS=0
    CYCLES=0
    CFG_CLEAR=0
    CFG_SET=0

    # TRCCONFIGR bits; 4 = cycle counting, 12 = return stack
    case $1 in
        bb0) ;;                                                       # Only what cannot be worked out from the image
        bb1) BB=1; OVERFLOWS=${MAX_OVERFLOWS:-30} ;;                  # Destination of every taken branch
        rs0) CFG_CLEAR=0x1000 ;;                                      # As bb0, return stack off
        cc)  CFG_SET=0x10; OVERFLOWS=${MAX_OVERFLOWS:-30}; CYCLES=1000 ;;  # As bb0, cycle counting on
        *)   return 1 ;;
    esac
}

family_gdb_ident()
{
    cat <<'GDBEOF'
_setAddressesETM4
printf "IDENT TRCIDR0=0x%08x\n", *(unsigned int*)((unsigned int)($TRCPRGCTLR) + 0x1DC)
printf "IDENT TRCIDR1=0x%08x\n", *(unsigned int*)((unsigned int)($TRCPRGCTLR) + 0x1E0)
printf "IDENT TRCIDR2=0x%08x\n", *(unsigned int*)((unsigned int)($TRCPRGCTLR) + 0x1E4)
printf "IDENT TRCIDR3=0x%08x\n", *(unsigned int*)((unsigned int)($TRCPRGCTLR) + 0x1E8)
printf "IDENT TRCIDR8=0x%08x\n", *(unsigned int*)((unsigned int)($TRCPRGCTLR) + 0x17C)
GDBEOF
}

family_gdb_tweak()
{
    family_variant "$1" || return 1

    # The ETM has to be idle while its configuration is changed
    cat <<GDBEOF
define etmtweak
  set *(\$TRCPRGCTLR) = 0
  shell sleep 0.2
  set *(\$TRCCONFIGR) = ((*(\$TRCCONFIGR)) & ~$CFG_CLEAR) | $CFG_SET
  set *(unsigned int*)((unsigned int)(\$TRCPRGCTLR) + 0x34) = 4
  set *(\$TRCPRGCTLR) = 1
  printf "TRCCONFIGR=0x%x\n", *(\$TRCCONFIGR)
end
GDBEOF
}

family_ident()
{
    # TRCIDR8 is the maximum speculation depth, which orbmortem has to be told (-S)
    [ -n "${SPEC_DEPTH:-}" ] || SPEC_DEPTH=$((ID_TRCIDR8))
}
