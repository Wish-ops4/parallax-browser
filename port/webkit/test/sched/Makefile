# schedprobe.elf: census and scheduling tests (see schedprobe.c).
#   make -C port/webkit/test/sched            (then tools/send.sh schedprobe.elf)
#   make -C port/webkit/test/sched apply PID=232 MASK=0xff [RT=10]
#   make -C port/webkit/test/sched smtprobe.elf
#   make -C port/webkit/test/sched unlockprobe.elf TITLE_PID=<pid of eboot.bin>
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
unlockprobe.elf: unlockprobe.c
	$(CC) $(CFLAGS) -DUNLOCK_TITLE_PID=$(TITLE_PID) -o $@ unlockprobe.c $(LDLIBS)
EXTRA_CLEAN += unlockprobe.elf
