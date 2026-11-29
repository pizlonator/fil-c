/* A `.size`-less function body ends at the trailing section switch, so the
   GLOBAL data label below is top-level content. arm64 does not collect
   WRITABLE sections into data objects, so this `.data` label falls through to
   the top-level scan and is rejected with the historical "label outside any
   function is not supported (globals cannot be made memory-safe automatically)"
   message — NOT "data in a function body", and NOT the readonly-collector's
   exported-data message (writable sections never reach it). */
	.text
	.global	f
	.type	f, %function
f:                              ;! long(void)
	mov	x0, #42
	ret
	.section	.data
	.global	mystr
mystr:
	.word	42
