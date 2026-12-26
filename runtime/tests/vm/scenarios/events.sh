# outside: a program with threads, event descriptors, locks and shared file memory goes on after everything was killed.
. /tmp/w/env.sh
again events
has "it goes on" $W/o2 "^went on as"
has "a sleeping thread" $W/o2 "^time goes on: 1"
for i in 0 3 6; do has "a signal to thread $i" $W/o2 "^signal to thread $i: 1"; done
for i in 0 1 2 3 4 5 6 7; do has "thread $i" $W/o2 "^thread $i: ended 1 own $((i * 11)) number 1 name waiter-$i"; done
has "an event and a pipe" $W/o2 "^event 7, data onetwo"
has "a counter and a timer" $W/o2 "^counter 1 timer 1 ready 1"
has "a signal and a process descriptor" $W/o2 "^signal by descriptor: 1"
has "memory shared with a file" $W/o2 "^file memory bEfore page"
has "watches of files" $W/o2 "^files seen: w3-c-100 w2-b-100 w2-b-200 next 1"
has "a log goes on" $W/o2 "^last"
has "locks on files" $W/o2 "^locks: 0 1 1 1"
has "new threads" $W/o2 "^new threads: 0"
has "to its end" $W/o2 "^over"
kill_all
cat $W/k.log
echo "@@end"
