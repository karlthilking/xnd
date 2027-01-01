ARCH            ?= arm64
BUILD           ?= .
TIMING          ?= 0
DEVELOPMENT     ?= 1
DEBUG           ?= 0

CC      := clang
CXX     := clang++

ifeq ($(DEBUG),1)
OPTFLAGS := -O0
else
OPTFLAGS := -O2
endif

VPATH := \
	xnd xnd/util xnd/platform xnd/platform/ucontext \
	xnd/coordinator xnd/pid xnd/wrappers xnd/synch

CFLAGS := \
	-std=c17 -Wall -Wno-deprecated-declarations \
	-Wimplicit-fallthrough -D_XOPEN_SOURCE \
	-DDEVELOPMENT=$(DEVELOPMENT) -DTIMING=$(TIMING) -DDEBUG=$(DEBUG) \
	-g $(OPTFLAGS) -arch $(ARCH) -iquote . -iquote ./include

CXXFLAGS := \
	-std=c++20 -Wall -Wno-deprecated-declarations \
	-Wimplicit-fallthrough -D_XOPEN_SOURCE \
	-DDEVELOPMENT=$(DEVELOPMENT) -DTIMING=$(TIMING) -DDEBUG=$(DEBUG) \
	-g $(OPTFLAGS) -arch $(ARCH) -iquote . -iquote ./include

libxnd-SRCS := \
        xnd_lib.c \
        pac.c \
        vm-common.c \
        vm-checkpoint.c \
        writeckpt.c \
        shared_cache.c \
        thread_info.c \
	tls.c \
        ckptfile.c \
        log.c \
        error.c \
        path.c \
        debug.c \
        signal.c \
        _setcontext.s \
        setcontext.c \
        pid_table.cpp \
        pid_table_common.cpp \
        io.c \
        exe.c \
        xnd_coord_api.c \
        xnd_coord_client.c \
	xnd_coord_common.c \
        time_wrappers.c \
        stdlib_wrappers.c \
        signal_wrappers.c \
        pthread_wrappers.c \
        file_wrappers.c \
        fd_table.c \
        pid_wrappers.c \
        fd.c \
        env.c \
        compress.c \
	wq_wrappers.c \
	workq.c \
	kevent.c \
	kevent-wrappers.c \
	ulock-wrappers.c \
	thread-port.c \
	thread-port-wrappers.c \
	xnd-ulock.c \
	xnd-sem.c

xnd-restart-internal-SRCS := \
        xnd_restart_internal.c \
        pac.c \
        vm-common.c \
        vm-restore.c \
        readckpt.c \
        shared_cache.c \
	io.c \
        error.c \
        path.c \
        setcontext.c \
        _setcontext.s

xnd-launch-SRCS := \
        xnd_launch.c \
        ckptfile.c \
        exe.c \
        macho.c \
        path.c \
        shared_cache.c \
        io.c \
        error.c \
        env.c \
        xnd_coord_api.c \
	xnd_coord_common.c

xnd-command-SRCS := \
	xnd_command.c \
	error.c \
	path.c \
	io.c \
	exe.c \
	xnd_coord_api.c \
	xnd_coord_common.c

xnd-coordinator-SRCS := \
        shared_cache.c \
        ckptfile.c \
        io.c \
        error.c \
        fd.c \
        env.c \
        path.c \
        pid_table_common.cpp \
        proc_list.c \
        xnd_coord.c \
	xnd_coord_common.c \
	xnd-id.c

xnd-restart-SRCS := \
        xnd_restart.cpp \
        exe.c \
        path.c \
        io.c \
        env.c \
        xnd_coord_api.c \
	xnd_coord_common.c \
        shared_cache.c \
        error.c \
        ckptfile.c \
        compress.c

xnd-print-SRCS := \
        xnd_print.c \
        compress.c \
        error.c \
        path.c \
        io.c \
	vm-common.c

xnd-macho-parse-SRCS := \
	xnd_macho_parse.c \
	io.c \
	error.c \
	path.c \
	macho.c

ALL := \
        $(BUILD)/xnd_launch \
        $(BUILD)/xnd_print \
        $(BUILD)/xnd_restart \
        $(BUILD)/xnd_restart_internal \
        $(BUILD)/xnd_command \
        $(BUILD)/xnd_coordinator \
        $(BUILD)/libxnd.dylib \
	$(BUILD)/xnd_macho_parse

# Core xnd executables only, excludes xnd_print and mach-o parser
CORE := \
	$(BUILD)/xnd_launch \
	$(BUILD)/xnd_restart \
	$(BUILD)/xnd_restart_internal \
	$(BUILD)/xnd_command \
	$(BUILD)/xnd_coordinator \
	$(BUILD)/libxnd.dylib

all: $(ALL)
core: $(CORE)

debug:
	$(MAKE) clean
	$(MAKE) DEBUG=1 all

release:
	$(MAKE) clean
	$(MAKE) DEBUG=0 all

$(BUILD):
	mkdir -p $@

objs-add-prefix = $(addprefix $(BUILD)/,$(1))
objs-add-suffix = $(addsuffix .$(1).o,$(basename $($(1)-SRCS)))
srcs-to-objs = $(call objs-add-prefix,$(call objs-add-suffix,$(1)))

# Pattern rules for the objects of program $(1) (named %.$(1).o),
# compiled with the program's extra flags in $(1)-FLAGS
define obj-rules
$$(BUILD)/%.$(1).o: %.c | $$(BUILD)
	$$(CC) $$(CFLAGS) $$($(1)-FLAGS) -c $$< -o $$@
$$(BUILD)/%.$(1).o: %.cpp | $$(BUILD)
	$$(CXX) $$(CXXFLAGS) $$($(1)-FLAGS) -c $$< -o $$@
$$(BUILD)/%.$(1).o: %.s | $$(BUILD)
	$$(CC) $$(CFLAGS) $$($(1)-FLAGS) -c $$< -o $$@
endef

PROGS := \
	libxnd xnd-restart xnd-launch xnd-print xnd-command \
	xnd-coordinator xnd-macho-parse
$(foreach p,$(PROGS),$(eval $(call obj-rules,$(p))))

xrcc-FLAGS := $(CFLAGS) -fsanitize=address,undefined
$(BUILD)/xrcc: xrcc.c | $(BUILD)
	$(CC) $(xrcc-FLAGS) -DCC='"$(CC)"' -o $@ $<

XRCC := $(BUILD)/xrcc
$(BUILD)/xnd_restart_internal: $(xnd-restart-internal-SRCS) | $(XRCC)
	$(XRCC) $(CFLAGS) -fno-stack-protector \
	-MF $(BUILD)/xnd-restart.d -o $@ $^

$(BUILD)/xnd-restart.d: $(BUILD)/xnd_restart_internal

libxnd-OBJS := $(call srcs-to-objs,libxnd)
libxnd-FLAGS := -DLIBXND_INTERNAL=1
libxnd-LDFLAGS := -dynamiclib -fPIC -lz
$(BUILD)/vm-checkpoint.libxnd.o: vm-checkpoint.c | $(BUILD)/xnd-restart.d
	$(CC) $(CFLAGS) $(libxnd-FLAGS) \
	$(shell cat $(BUILD)/xnd-restart.d) -c $< -o $@
$(BUILD)/libxnd.dylib: $(libxnd-OBJS) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(libxnd-LDFLAGS) -o $@ $^
	dsymutil $@

xnd-restart-OBJS := $(call srcs-to-objs,xnd-restart)
$(BUILD)/xnd_restart: $(xnd-restart-OBJS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -lz -o $@ $^
	dsymutil $@

xnd-launch-OBJS = $(call srcs-to-objs,xnd-launch)
$(BUILD)/xnd_launch: $(xnd-launch-OBJS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $^
	dsymutil $@

xnd-print-OBJS = $(call srcs-to-objs,xnd-print)
$(BUILD)/xnd_print: $(xnd-print-OBJS) | $(BUILD)
	$(CC) $(CFLAGS) -lz -o $@ $^
	dsymutil $@

xnd-command-OBJS = $(call srcs-to-objs,xnd-command)
$(BUILD)/xnd_command: $(xnd-command-OBJS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $^
	dsymutil $@

xnd-coordinator-OBJS = $(call srcs-to-objs,xnd-coordinator)
$(BUILD)/xnd_coordinator: $(xnd-coordinator-OBJS) | $(BUILD)
	$(CXX) $(CXXFLAGS) -o $@ $^
	dsymutil $@

xnd-macho-parse-OBJS = $(call srcs-to-objs,xnd-macho-parse)
$(BUILD)/xnd_macho_parse: $(xnd-macho-parse-OBJS) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $^
	dsymutil $@

$(BUILD)/segpatch: xnd/segpatch.c | $(BUILD)
	$(CC) $(CFLAGS) -o $@ $<

test:	
	$(MAKE) -C test all

clean:
	rm -rf *.dSYM *-checkpoints
	rm -f $(ALL) *.dylib *.o *.ckpt *.dat *.xnd
	rm -f $(BUILD)/segpatch $(BUILD)/xrcc
	rm -f $(BUILD)/xnd-restart.d
	rm -rf $(ALL) *.dylib *.o *.ckpt *.dat *.dSYM
	rm -f xnd_coordinator_v0 ~/.xnd/*.log
	rm -f $(BUILD)/segpatch $(BUILD)/xrcc $(BUILD)/xnd-restart.d
	find -E . -regex '.*xnd-[0-9A-F]{8}\.d' -prune -exec rm -rf {} \;

.PHONY: all clean test
.INTERMEDIATE: \
	$(libxnd-OBJS) \
	$(xnd-restart-OBJS) \
	$(xnd-coordinator-OBJS) \
	$(xnd-print-OBJS) \
	$(xnd-macho-parse-OBJS) \
	$(xnd-launch-OBJS) \
	$(xnd-command-OBJS) \
	$(BUILD)/segpatch \
	$(BUILD)/xrcc
