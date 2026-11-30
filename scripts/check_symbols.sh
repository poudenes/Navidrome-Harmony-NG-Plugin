#!/bin/sh
# The plugin must also start on Harmony-NG 3 Hubs (stock Linux 2.6.31, uClibc 0.9.30): it may
# import only C library functions that Hub has. The list holds the imports of the official plugins
# released for Harmony-NG 3 (android-tv, roku-ecp, sony-bravia) plus a few basic functions every
# uClibc has. No <ctype.h> (__ctype_*) and no floating point (strtod, printf %f).
# Usage: check_symbols.sh <readelf> <binary>
set -eu
READELF=$1
BIN=$2
ALLOWED=" _ITM_deregisterTMCloneTable _ITM_registerTMCloneTable _Jv_RegisterClasses __deregister_frame_info
 __errno_location __fgetc_unlocked __register_frame_info __uClibc_main accept atoi bind clock_gettime close
 connect fclose fcntl fgetc fgets fopen fprintf fread free freeaddrinfo fscanf fsync getaddrinfo getenv getpid
 getsockopt inet_ntop inet_pton listen malloc memchr memcmp memcpy memmove memset mkdir open perror poll printf
 puts read realloc recv rename select send sendto setlinebuf setsockopt setvbuf signal snprintf socket sscanf
 stdout strcasecmp strchr strcmp strcpy strcspn strerror strlen strncasecmp strncmp strncpy strpbrk strstr strtol
 strtoul strtoull time unlink usleep vsnprintf write"
ALLOWED=" $(echo $ALLOWED) "   # one line, single spaces: " name " matches whole names only
SYMS=$("$READELF" --dyn-syms -W "$BIN")   # a failing readelf stops here (set -e)
IMPORTS=$(printf '%s\n' "$SYMS" | awk '$7 == "UND" && $8 != "" {sub(/@.*/, "", $8); print $8}')
[ -n "$IMPORTS" ] || { echo "[!] no imports read from $BIN" >&2; exit 1; }
bad=""
for s in $IMPORTS; do
    case "$s" in br_*) continue ;; esac            # the Hub's libbearssl.so.0
    case "$ALLOWED" in *" $s "*) ;; *) bad="$bad $s" ;; esac
done
if [ -n "$bad" ]; then
    echo "[!] $BIN imports functions a Harmony-NG 3 Hub may lack:$bad" >&2
    exit 1
fi
echo "[+] $BIN: every import is available on Harmony-NG 3 and 4"
