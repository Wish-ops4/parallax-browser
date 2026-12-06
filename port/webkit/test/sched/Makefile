# schedprobe.elf: census and scheduling tests (see schedprobe.c).
#   make -C port/webkit/test/sched            (then tools/send.sh schedprobe.elf)
#   make -C port/webkit/test/sched apply PID=232 MASK=0xff [RT=10]
ELF := schedprobe.elf
include ../../../../spikes/common/payload.mk
CFLAGS := $(filter-out -Werror,$(CFLAGS))
LDLIBS := -lkernel_sys -lpthread
$(ELF): schedprobe.c
	$(CC) $(CFLAGS) -o $@ schedprobe.c $(LDLIBS)
apply: schedprobe.c
	$(CC) $(CFLAGS) -DAPPLY_PID=$(PID) -DAPPLY_MASK=$(MASK) $(if $(RT),-DAPPLY_RT=$(RT)) -o apply.elf schedprobe.c $(LDLIBS)
EXTRA_CLEAN := apply.elf
smtprobe.elf: smtprobe.c
	$(CC) $(CFLAGS) -o $@ smtprobe.c $(LDLIBS)
EXTRA_CLEAN += smtprobe.elf
