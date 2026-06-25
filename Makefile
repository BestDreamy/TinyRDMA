CC      ?= gcc
CFLAGS  ?= -O2 -Wall -g
LDLIBS  := -libverbs

rc_pp: rc_pp.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f rc_pp

.PHONY: clean

# Start as server:
# ./rc_pp

# Start as client:
# ./rc_pp <server_ip>  
