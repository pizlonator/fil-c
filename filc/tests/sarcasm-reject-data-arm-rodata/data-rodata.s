/* An EXPORTED label in a read-only data section names bytes that arm64 sarcasm
   cannot give a capability automatically: arm64 collects readonly LOCAL data
   objects only, and an exported data object would need the x86_64 getter
   machinery (extern `global ptr` access is not supported on arm64), so it is
   rejected with the exported-data message. */
	.text
	.global	f
	.type	f, %function
f:                              ;! unsigned(void)
	mov	x0, #42
	ret
	.size	f, .-f
	.section	.rodata
	.global	mystr
mystr:
	.ascii	"hello world"
