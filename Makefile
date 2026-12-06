CFLAGS ?= -O2 -g
WEMO_LIBS ?= -levent -lcurl -lxml2 -ljson-c
XML_INCLUDE ?= /usr/include/libxml2

wemo-server: wemo_server.c .build/wemo_dashboard.inc
	$(CC) $(CPPFLAGS) -I.build -I$(XML_INCLUDE) $(CFLAGS) -std=c11 -Wall -Wextra -Wpedantic $(LDFLAGS) -o $@ wemo_server.c $(WEMO_LIBS)

.build/wemo_dashboard.inc: wemo_dashboard.html
	mkdir -p .build
	xxd -i -n wemo_dashboard_html $< > $@
