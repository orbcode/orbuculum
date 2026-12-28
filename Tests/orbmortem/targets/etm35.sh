# What hwtest.sh needs to know about an ETMv3.5 trace source. Sourced by the profile of a target that has one.
# See targets/etm4.sh for what a trace protocol family has to provide.

TRACE_PROTO=${TRACE_PROTO:-ETM3.5}
FAMILY_VARIANTS="bb0 bb1"
FAMILY_REFERENCE=1

family_variant()
{
    BB=0
    OVERFLOWS=0
    CYCLES=0
    CFG_CLEAR=0
    CFG_SET=0

    case $1 in
        bb0) ;;                                                       # Only what cannot be worked out from the image
        bb1) BB=1; OVERFLOWS=${MAX_OVERFLOWS:-30} ;;                  # Destination of every taken branch
        *)   return 1 ;;
    esac
}

family_gdb_ident()
{
    cat <<'GDBEOF'
setTRCENA
printf "IDENT ETMIDR=0x%08x\n", *(unsigned int*)($ETMBASE + 0x1E4)
printf "IDENT ETMCCR=0x%08x\n", *(unsigned int*)($ETMBASE + 0x004)
printf "IDENT ETMCCER=0x%08x\n", *(unsigned int*)($ETMBASE + 0x1E8)
printf "IDENT ETMSCR=0x%08x\n", *(unsigned int*)($ETMBASE + 0x014)
GDBEOF
}

family_gdb_tweak()
{
    family_variant "$1" || return 1

    # The ETM has to be in its programming state (ETMCR bit 10) while its configuration is changed
    cat <<GDBEOF
define etmtweak
  set *(unsigned int*)(\$ETMBASE) |= (1<<10)
  set *(unsigned int*)(\$ETMBASE) = ((*(unsigned int*)(\$ETMBASE)) & ~$CFG_CLEAR) | $CFG_SET
  set *(unsigned int*)(\$ETMBASE) &= ~(1<<10)
  printf "ETMCR=0x%x\n", *(unsigned int*)(\$ETMBASE)
end
GDBEOF
}

family_ident()
{
    # There is no speculation in ETMv3.5
    SPEC_DEPTH=${SPEC_DEPTH:-0}
}
