# What /proc says of programs.
echo "== processes"; (ulimit -Sn 500; ulimit -Hn 700; ulimit -Sc 0; ulimit -Hc 4; python3 -S proc.py 2>&1)
echo "== starts"
printf '#!/bin/sh\necho "$# $0 $1"\n' > /tmp/count
printf '#!/tmp/outer -a\n' > /tmp/nested
printf '#!/bin/sh -e\necho "$@"\n' > /tmp/outer
chmod 755 /tmp/count /tmp/nested /tmp/outer
./start_many 40
