# outside: a program learns of the phone's network interfaces although Android tells an app nothing of them.
. /tmp/w/env.sh
cat > $R/root/look.sh <<'Y'
$IP link; $IP addr | grep -v valid_lft; $IP route show table local | sort; $IP -o link show lo; $IP link show nosuch; $IP route get 127.0.0.1
$IP link set lo down; $IP link add x type dummy; true
Y
mkdir $W/bin; printf '#!/bin/sh\nexec %s/usr/lib/ld-linux-aarch64.so.1 --library-path %s/usr/lib/aarch64-linux-gnu %s/usr/bin/ip "$@"\n' $R $R $R > $W/bin/ip; chmod 755 $W/bin/ip
IP=$W/bin/ip sh $R/root/look.sh > $W/native 2>&1
start_keeper --hide-links
IP=ip inside /bin/sh /root/look.sh > $W/inside 2>&1
sed -i 's/ uid [0-9]*//' $W/native $W/inside # the keeper has asked
cmp -s $W/native $W/inside && echo "ok the same as the kernel tells" || { echo "FAIL the same as the kernel tells"; diff $W/native $W/inside; }
check "libc's list" "$(inside /usr/bin/python3 -S -c 'import socket; print(socket.if_nameindex(), socket.if_nametoindex("lo"))')" "[(1, 'lo')] 1"
cat $W/native; cat $W/k.log
echo @@end
