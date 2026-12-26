# outside: two processes with sockets of every kind go on after everything was killed.
. /tmp/w/env.sh
again sockets
has "a pair of sockets between two processes" $W/o2 "^child: 5 HELLO flags 1"
has "messages with their lengths" $W/o2 "^message: 5 first, 0 , 7 second!"
has "a half closed pair" $W/o2 "^half closed: 10 last words, then 0, back 4 back"
has "one whose other end is gone" $W/o2 "^left alone: 3 bye, then 0"
has "a connection that broke" $W/o2 "^connection: event 1 for it 1 read -104 write 1 option 1; other end -104; by name 0"
has "a server" $W/o2 "^port: 0 event 1 on it 1, 6 served"
has "a server with a name, and one nobody sees" $W/o2 "^names: 0 640 0"
has "datagrams" $W/o2 "^udp: 8 datagram"
has "both to their end" $W/o2 "^child ended: 5"
kill_all
cat $W/k.log
echo "@@end"
