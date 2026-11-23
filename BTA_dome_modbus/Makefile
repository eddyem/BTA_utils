# run `make DEF=...` to add extra defines
CLIENT := dome_client
SERVER := dome_server
CFLAGS += -O2 -Wall -Wextra -Wno-trampolines -pthread -fdata-sections -ffunction-sections
LDFLAGS += -Wl,--gc-sections -Wl,--discard-all -pthread -lusefull_macros -lm -lssl -lcrypto
DEFINES := $(DEF) -D_GNU_SOURCE -D_XOPEN_SOURCE=1111
SOBJDIR := mkserver
COBJDIR := mkclient
COMMSRCS := sslsock.c daemon.c cmdlnopts.c main.c
SSRC := server.c motors.c io.c $(COMMSRCS)
CSRC := client.c bta_shdata.c $(COMMSRCS)
SOBJS := $(addprefix $(SOBJDIR)/, $(SSRC:%.c=%.o))
COBJS := $(addprefix $(COBJDIR)/, $(CSRC:%.c=%.o))
SDEPS := $(SOBJS:.o=.d)
CDEPS := $(COBJS:.o=.d)
CC = gcc

TARGFILE := build.target

ifeq ($(shell test -e $(TARGFILE) && printf yes),yes)
	CUR_TARGET := $(strip $(file < $(TARGFILE)))
else
	CUR_TARGET :=
endif

# Определяем целевой режим сборки глобально
ifneq ($(filter debug,$(MAKECMDGOALS)),)
	TARGET := DEBUG
else ifneq ($(filter release,$(MAKECMDGOALS)),)
	TARGET := RELEASE
else ifeq ($(CUR_TARGET),DEBUG)
	TARGET := DEBUG
else
	TARGET := RELEASE
endif

ifeq ($(TARGET),DEBUG)
	.DEFAULT_GOAL := debug
else
	.DEFAULT_GOAL := release
endif

release: CFLAGS += -flto
release: LDFLAGS += -flto
release: $(TARGFILE) $(CLIENT) $(SERVER)

debug: CFLAGS += -DEBUG -Werror -g
debug: $(TARGFILE) $(CLIENT) $(SERVER)

# Если цель сменилась (или файла еще нет), форсируем обновление build.target
ifneq ($(CUR_TARGET),$(TARGET))
.PHONY: $(TARGFILE)
endif

$(TARGFILE):
	@echo -e "\tTARGET: $(TARGET)\n"
	@echo "$(TARGET)" > $(TARGFILE)

$(COBJS) $(SOBJS): $(TARGFILE)

$(CLIENT) : DEFINES += -DCLIENT
$(CLIENT) : LDFLAGS += -lcrypt
$(CLIENT) : $(COBJS)
	@echo -e "\tLD $(CLIENT)"
	$(CC) $(COBJS) -o $(CLIENT) $(LDFLAGS)

$(SERVER) : DEFINES += -DSERVER
$(SERVER) : LDFLAGS += -lmodbus
$(SERVER) : $(SOBJS)
	@echo -e "\tLD $(SERVER)"
	$(CC) $(SOBJS) -o $(SERVER) $(LDFLAGS)

$(SOBJDIR) $(COBJDIR):
	@mkdir -p $@

ifneq ($(MAKECMDGOALS),clean)
-include $(SDEPS)
-include $(CDEPS)
endif

$(COBJDIR)/%.o: %.c | $(COBJDIR)
	@echo -e "\tCC $<"
	$(CC) -MP -MMD -c $(CFLAGS) $(DEFINES) -o $@ $<

$(SOBJDIR)/%.o: %.c | $(SOBJDIR)
	@echo -e "\t\tCC $<"
	$(CC) -MP -MMD -c $(CFLAGS) $(DEFINES) -o $@ $<

clean:
	@echo -e "\t\tCLEAN"
	@rm -rf $(SOBJDIR) $(COBJDIR) $(TARGFILE) 2>/dev/null || true

xclean: clean
	@rm -f $(CLIENT) $(SERVER)

.PHONY: release debug clean xclean
