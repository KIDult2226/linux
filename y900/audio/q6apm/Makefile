obj-m := snd-q6apm.o q6apm-dai.o
snd-q6apm-y := q6apm.o audioreach.o topology.o skt_stereo.o aw_pair.o aw_bank.o
ccflags-y += -I$(src) -I$(srctree)/sound/soc/codecs
asflags-y += -Wa,-I$(src)
$(obj)/aw_bank.o: $(src)/sp-bank.bin $(src)/sp-re.bin
