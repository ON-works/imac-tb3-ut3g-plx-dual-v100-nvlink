CC      := gcc
CFLAGS  := -Wall -Wextra -Werror -O2 -std=c11

test: test_req_policy
	./test_req_policy

test_req_policy: test_req_policy.c v100_req_policy.c v100_req_policy.h
	$(CC) $(CFLAGS) test_req_policy.c v100_req_policy.c -o $@

clean:
	rm -f test_req_policy

.PHONY: test clean
