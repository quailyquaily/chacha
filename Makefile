CC = ftlc
OUT = build/$(CC)
TLS = vendor/mbedtls
FLAGS = -std=gnu23 -O3 -Im0 -I$(TLS)/include -I$(TLS)/library -DMBEDTLS_CONFIG_FILE='"tls_config.h"'
SOURCES = $(wildcard $(TLS)/library/*.c)
HEADERS = m0/tls_config.h $(wildcard $(TLS)/include/*/*.h $(TLS)/library/*.h)
.DEFAULT_GOAL := stream
.PHONY: m0 full check
m0: $(OUT)/probe
$(OUT):
	mkdir -p $@
full: | $(OUT)
	@$(CC) $(FLAGS) m0/probe.c $(SOURCES) vendor/yyjson/yyjson.c -o $(OUT)/full
$(OUT)/libtls.a: $(SOURCES) $(HEADERS) Makefile | $(OUT)
	@cd $(OUT) && $(CC) $(subst -I,-I../../,$(FLAGS)) -c $(addprefix ../../,$(SOURCES))
	ar rcs $@ $(OUT)/*.o
$(OUT)/probe: m0/probe.c $(OUT)/libtls.a m0/dns.h
	$(CC) $(FLAGS) $(filter-out %.h,$^) -o $@
check: m0
	python3 m0/check.py $(OUT)/probe

SDK = src/client.c src/models.c src/pricing.c src/providers/request.c src/emulation.c src/net/http.c src/net/https.c src/providers/openai.c src/providers/responses.c vendor/yyjson/yyjson.c
SDKFLAGS = $(FLAGS) -Iinclude -Isrc -Ivendor/yyjson
SDKHEAD = src/providers/openai_internal.h src/rates.inc src/internal.h include/chacha/chacha.h vendor/yyjson/yyjson.h
.PHONY: stream sdk test
stream: $(OUT)/stream
sdk: $(OUT)/libchacha.a
$(OUT)/stream: $(SDK) $(SDKHEAD) $(SOURCES) $(HEADERS) cmd/stream.c Makefile | $(OUT)
	@$(CC) $(SDKFLAGS) $(SDK) $(SOURCES) cmd/stream.c -o $@
$(OUT)/libchacha.a: $(SDK) $(SDKHEAD) $(OUT)/libtls.a
	mkdir -p $(OUT)/sdk
	@cd $(OUT)/sdk && $(CC) $(subst -I,-I../../../,$(SDKFLAGS)) -c $(addprefix ../../../,$(SDK))
	ar rcs $@ $(OUT)/sdk/*.o $(OUT)/*.o
$(OUT)/example: cmd/stream.c $(OUT)/libchacha.a
	$(CC) -std=gnu23 -Iinclude $^ -o $@
$(OUT)/offline $(OUT)/advanced $(OUT)/protocols $(OUT)/mapping $(OUT)/prices $(OUT)/bench: $(OUT)/%: tests/%.c $(OUT)/libchacha.a
	$(CC) $(SDKFLAGS) $^ -o $@
test: $(OUT)/offline $(OUT)/advanced $(OUT)/protocols $(OUT)/example
	$(OUT)/offline
	$(OUT)/advanced
	$(OUT)/protocols

.PHONY: integration compare sanitize
integration: $(OUT)/example
	python3 tests/https.py $<
compare: $(OUT)/mapping $(OUT)/prices $(OUT)/protocols
	sh tests/compare.sh $^
SAN = -g -O0 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
sanitize: build/asan/offline build/asan/advanced build/asan/protocols build/asan/mapping
	build/asan/offline
	build/asan/advanced
	build/asan/protocols
	build/asan/mapping <tests/fixtures/models.txt >/dev/null
build/asan/%: tests/%.c build/asan/libchacha.a
	gcc $(SDKFLAGS) $(SAN) $^ -o $@
build/asan/libchacha.a: $(SDK) $(SDKHEAD) $(SOURCES) $(HEADERS) Makefile
	mkdir -p build/asan
	@cd build/asan && gcc $(subst -I,-I../../,$(SDKFLAGS)) $(SAN) -c $(addprefix ../../,$(SDK) $(SOURCES))
	ar rcs $@ build/asan/*.o
