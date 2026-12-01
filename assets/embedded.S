.section .rodata
.balign 16
.global geist_start, geist_end, geist_medium_start, geist_medium_end
.global geist_mono_start, geist_mono_end, sound_icons
.global sound_config_start, sound_config_end
geist_start:
.incbin "assets/Geist-Regular.ttf"
geist_end:
.balign 16
geist_medium_start:
.incbin "assets/Geist-Medium.ttf"
geist_medium_end:
.balign 16
geist_mono_start:
.incbin "assets/GeistMono-Regular.ttf"
geist_mono_end:
sound_icons:
.incbin "assets/icons.alpha"
sound_config_start:
.incbin "config.ini"
sound_config_end:
.section .note.GNU-stack,"",%progbits
