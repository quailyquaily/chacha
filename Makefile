CC = ftlc
OUT = build/$(CC)
TLS = vendor/mbedtls
FLAGS = -std=gnu23 -O3 -Im0 -I$(TLS)/include -I$(TLS)/library -DMBEDTLS_CONFIG_FILE='"tls_config.h"'
ifneq ($(CC),ftlc)
FLAGS += -pthread
endif
FLAGS += $(EXTRA)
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
	@cd $(OUT) && $(CC) $(subst -I,-I$(CURDIR)/,$(FLAGS)) -c $(addprefix $(CURDIR)/,$(SOURCES))
	ar rcs $@ $(OUT)/*.o
$(OUT)/probe: m0/probe.c $(OUT)/libtls.a m0/dns.h
	$(CC) $(FLAGS) $(filter-out %.h,$^) -o $@
check: m0
	python3 m0/check.py $(OUT)/probe

SDK = src/subscription.c src/services.c src/evaluate.c src/vectors.c src/images.c src/audio.c src/realtime.c src/service_pricing.c src/config.c src/providers/gemini.c src/providers/bedrock.c src/providers/cloudflare.c src/client.c src/models.c src/pricing.c src/providers/request.c src/emulation.c src/net/http.c src/net/https.c src/providers/openai.c src/providers/responses.c src/providers/anthropic.c vendor/yyjson/yyjson.c
SDKFLAGS = $(FLAGS) -Iinclude -Isrc -Ivendor/yyjson
SDKHEAD = include/chacha/subscription.h src/services.h include/chacha/services.h src/service_rates.inc src/providers/openai_internal.h src/rates.inc src/internal.h include/chacha/chacha.h vendor/yyjson/yyjson.h
.PHONY: stream sdk test
stream: $(OUT)/stream
sdk: $(OUT)/libchacha.a
$(OUT)/stream: $(SDK) $(SDKHEAD) $(SOURCES) $(HEADERS) cmd/stream.c cmd/config.c cmd/config.h Makefile | $(OUT)
	@$(CC) $(SDKFLAGS) $(SDK) $(SOURCES) cmd/stream.c cmd/config.c -o $@
$(OUT)/libchacha.a: $(SDK) $(SDKHEAD) $(OUT)/libtls.a
	mkdir -p $(OUT)/sdk
	@cd $(OUT)/sdk && $(CC) $(subst -I,-I$(CURDIR)/,$(SDKFLAGS)) -c $(addprefix $(CURDIR)/,$(SDK))
	ar rcs $@ $(OUT)/sdk/*.o $(OUT)/*.o
$(OUT)/example: cmd/stream.c cmd/config.c cmd/config.h $(OUT)/libchacha.a
	$(CC) $(FLAGS) -Iinclude $(filter-out %.h,$^) -o $@
$(OUT)/offline $(OUT)/advanced $(OUT)/protocols $(OUT)/native $(OUT)/services $(OUT)/mapping $(OUT)/prices $(OUT)/https_bench $(OUT)/bench: $(OUT)/%: tests/%.c $(OUT)/libchacha.a
	$(CC) $(SDKFLAGS) $^ -o $@
test: $(OUT)/offline $(OUT)/advanced $(OUT)/protocols $(OUT)/native $(OUT)/services $(OUT)/example
	$(OUT)/offline
	$(OUT)/advanced
	$(OUT)/protocols
	$(OUT)/native
	$(OUT)/services

.PHONY: integration compare sanitize
integration: $(OUT)/example $(OUT)/services tools
	python3 tests/https.py $<
	python3 tests/services_https.py $(OUT)/services
	python3 tests/subscriptions.py $(OUT)/subscriptionproxy
	python3 tests/tools.py $(OUT)
compare: $(OUT)/mapping $(OUT)/prices $(OUT)/protocols $(OUT)/native $(OUT)/services
	sh tests/compare.sh $^
SAN = -g -O0 -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
sanitize: build/asan/offline build/asan/advanced build/asan/protocols build/asan/native build/asan/services build/asan/mapping
	build/asan/offline
	build/asan/advanced
	build/asan/protocols
	build/asan/native
	build/asan/services
	build/asan/mapping <tests/fixtures/models.txt >/dev/null
build/asan/%: tests/%.c build/asan/libchacha.a
	gcc $(SDKFLAGS) $(SAN) $^ -o $@
build/asan/libchacha.a: $(SDK) $(SDKHEAD) $(SOURCES) $(HEADERS) Makefile
	mkdir -p build/asan
	@cd build/asan && gcc $(subst -I,-I../../,$(SDKFLAGS)) $(SAN) -c $(addprefix ../../,$(SDK) $(SOURCES))
	ar rcs $@ build/asan/*.o

.PHONY: tools modelcheck speedtest evalbench imagetest subscriptionproxy
tools: modelcheck speedtest evalbench imagetest subscriptionproxy
modelcheck speedtest evalbench imagetest subscriptionproxy: %: $(OUT)/%
$(OUT)/speedtest $(OUT)/modelcheck: cmd/config.c cmd/config.h
$(OUT)/subscriptionproxy: cmd/proxy.c
$(OUT)/speedtest $(OUT)/modelcheck $(OUT)/imagetest $(OUT)/evalbench $(OUT)/subscriptionproxy: $(OUT)/%: cmd/%.c cmd/args.h $(OUT)/libchacha.a
	$(CC) $(SDKFLAGS) $(filter %.c,$^) $(OUT)/libchacha.a -o $@

.PHONY: sanitize-tools
sanitize-tools: $(addprefix build/asan/,modelcheck speedtest evalbench imagetest subscriptionproxy)
	python3 tests/subscriptions.py build/asan/subscriptionproxy
	python3 tests/tools.py build/asan
build/asan/modelcheck build/asan/speedtest: cmd/config.c cmd/config.h
build/asan/subscriptionproxy: cmd/proxy.c
build/asan/modelcheck build/asan/speedtest build/asan/evalbench build/asan/imagetest build/asan/subscriptionproxy: build/asan/%: cmd/%.c cmd/args.h build/asan/libchacha.a
	gcc $(SDKFLAGS) $(SAN) $(filter %.c,$^) build/asan/libchacha.a -o $@
