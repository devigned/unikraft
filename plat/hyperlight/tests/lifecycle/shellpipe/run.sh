/bin/sh /litmus/lane.sh 1 > /tmp/result1 &
a=$!
/bin/sh /litmus/lane.sh 2 > /tmp/result2 &
b=$!
/bin/sh /litmus/lane.sh 3 > /tmp/result3 &
c=$!
rc=0
wait "$a" || rc=1
wait "$b" || rc=1
wait "$c" || rc=1
[ "$rc" = 0 ] || exit 1
for lane in 1 2 3; do
	read -r datum < "/tmp/result$lane" || exit 2
	[ "$datum" = "lane$lane=$((lane + 20))" ] || exit 3
	printf '%s\n' "$datum" || exit 4
done
printf 'shellpipe: 3 parents reaped, 9 stages passed\n'
