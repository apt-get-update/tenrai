#!/bin/sh
# badge.sh LABEL VALUE [SCORE] > FILE.svg: a README badge as shields.io's, ASCII only
# (about 7 px a character in Verdana 11 px). SCORE: none = teal, fail = red, a percent =
# teal from 90, yellow-green from 75, yellow from 60, red below.
l=$1 v=$2 c='#26a084'
case ${3-} in
fail) c='#e05d44' ;;
[0-9]*)
	p=${3%%[.%]*}
	if [ "$p" -ge 90 ]; then c='#26a084'; elif [ "$p" -ge 75 ]; then c='#a4a61d'; elif [ "$p" -ge 60 ]; then c='#dfb317'; else c='#e05d44'; fi ;;
esac
lw=$((${#l} * 7 + 12)) vw=$((${#v} * 7 + 12))
printf '<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="20" role="img" aria-label="%s: %s"><title>%s: %s</title>' $((lw + vw)) "$l" "$v" "$l" "$v"
printf '<rect width="%d" height="20" rx="3" fill="#555"/><rect x="%d" width="%d" height="20" rx="3" fill="%s"/><rect x="%d" width="4" height="20" fill="%s"/>' $((lw + 4)) "$lw" "$vw" "$c" "$lw" "$c"
printf '<g fill="#fff" text-anchor="middle" font-family="Verdana,DejaVu Sans,sans-serif" font-size="11"><text x="%d" y="14">%s</text><text x="%d" y="14">%s</text></g></svg>\n' $((lw / 2)) "$l" $((lw + vw / 2)) "$v"
