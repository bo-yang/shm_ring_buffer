CC=g++
CFLAGS=-c -g -Wall
LDFLAGS=-lpthread
SOURCES=test_shmringbuffer.cc
OBJECTS=$(SOURCES:.cc=.o)
EXECUTABLE=shmringbuf

all: $(SOURCES) $(EXECUTABLE)
    
$(EXECUTABLE): $(OBJECTS) 
	$(CC) $(OBJECTS) -o $@ $(LDFLAGS)

.cc.o:
	$(CC) $(CFLAGS) $< -o $@

check: shmringbuffer.hh test_ring_ops.cc
	$(CC) -O2 -Wall -Wextra test_ring_ops.cc -o test_ring_ops $(LDFLAGS) -lrt
	./test_ring_ops

clean:
	rm -f $(OBJECTS) $(EXECUTABLE) test_ring_ops
