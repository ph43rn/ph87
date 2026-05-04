CC ?= gcc
CFLAGS ?= -O3 -march=native -Wall -Wextra
LDLIBS ?= -lm

.PHONY: all clean validate validate-l3 sweep-l3 load-l3 payload payload-l3

all: ph87

ph87: ph87.c
	$(CC) $(CFLAGS) $< $(LDLIBS) -o $@

validate: ph87
	PH87_VALIDATE=1 PH87_VERBOSE_BITS=0 ./ph87

validate-l3: ph87
	PH87_CHANNEL=l3 PH87_VALIDATE=1 PH87_VERBOSE_BITS=0 ./ph87

sweep-l3: ph87
	PH87_CHANNEL=l3 PH87_SWEEP_CORES=1 PH87_VERBOSE_BITS=0 ./ph87

load-l3: ph87
	PH87_CHANNEL=l3 PH87_VALIDATE=1 PH87_LOAD_WORKERS=4 PH87_VERBOSE_BITS=0 ./ph87

payload: ph87
	PH87_INPUT_FILE=$${PH87_INPUT_FILE:-$$HOME/Desktop/ph87_demo_secret.txt} PH87_PAYLOAD_REPEAT=$${PH87_PAYLOAD_REPEAT:-5} PH87_VERBOSE_BITS=0 ./ph87

payload-l3: ph87
	PH87_CHANNEL=l3 PH87_INPUT_FILE=$${PH87_INPUT_FILE:-$$HOME/Desktop/ph87_demo_secret.txt} PH87_PAYLOAD_REPEAT=$${PH87_PAYLOAD_REPEAT:-5} PH87_VERBOSE_BITS=0 ./ph87

clean:
	rm -f ph87 results/*.csv results/*.log
