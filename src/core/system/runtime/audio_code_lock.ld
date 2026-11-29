/* Groups the audio playback code into one page-aligned range so code_lock_audio()
 * can mlock just that. Used with -Wl,-T on target builds; INSERT keeps the
 * default layout for everything else. */
SECTIONS
{
  .text.audio_lock : ALIGN(4096)
  {
    __audio_lock_start = .;
    */audio/engine/*.o(.text .text.*)
    */audio/effects/*.o(.text .text.*)
    */audio/output/*.o(.text .text.*)
    */audio/readers/*.o(.text .text.*)
    */audio/timing/*.o(.text .text.*)
    */audio/visualization/*.o(.text .text.*)
    */tinyalsa/*.o(.text .text.*)
    */sonic/*.o(.text .text.*)
    *libc.a:*(.text .text.*)
    *libgcc.a:*(.text .text.*)
    . = ALIGN(4096);
    __audio_lock_end = .;
  }
}
INSERT BEFORE .text;
