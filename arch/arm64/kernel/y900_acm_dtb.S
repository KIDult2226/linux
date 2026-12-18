.section .init.rodata, "a"
.balign 8
.global y900_acm_dtb_begin
y900_acm_dtb_begin:
.incbin "arch/arm64/boot/dts/qcom/sm8750-lenovo-y900-acm.dtb"
.global y900_acm_dtb_end
y900_acm_dtb_end:
