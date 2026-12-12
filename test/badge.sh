#!/bin/sh
# badge.sh LABEL VALUE > FILE.svg: a README badge, ink grey and moss green, ASCII only
# (about 7 px a character in Verdana 11 px).
l=$1 v=$2
lw=$((${#l} * 7 + 12)) vw=$((${#v} * 7 + 12))
printf '<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="20" role="img" aria-label="%s: %s"><title>%s: %s</title>' $((lw + vw)) "$l" "$v" "$l" "$v"
printf '<rect width="%d" height="20" rx="3" fill="#3b3a36"/><rect x="%d" width="%d" height="20" rx="3" fill="#5b7340"/><rect x="%d" width="4" height="20" fill="#5b7340"/>' $((lw + 4)) "$lw" "$vw" "$lw"
printf '<g fill="#fff" text-anchor="middle" font-family="Verdana,DejaVu Sans,sans-serif" font-size="11"><text x="%d" y="14">%s</text><text x="%d" y="14">%s</text></g></svg>\n' $((lw / 2)) "$l" $((lw + vw / 2)) "$v"
