all:
	gcc -Wall -O2 -o gc_server gc_server.c

win:
	gcc -Wall -O2 -o gc_server.exe gc_server.c -lws2_32 -lpsapi

run: all
	./gc_server

clean:
	rm -f gc_server gc_server.exe
