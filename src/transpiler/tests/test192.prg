// Test 192: a PUBLIC declared inside an IF is a field too.
//
// `IF Type( "oDial192" ) != "O"` / `PUBLIC oDial192 := Dial192():New()`:
// the reftab registers a PUBLIC wherever in its routine it stands, and the
// file that owns it (the first by path to declare it) must declare its
// field. Until 2026-12-01 the owner's field was emitted for a routine's own
// statements only, so a PUBLIC nested in an IF, a loop, a CASE or a SEQUENCE
// had none and every reader was CS0103: EasiPOS's unit suites each made the
// program's publics so (`public oHWFlags := HWFlags():New()` inside an IF),
// and when a suite's file came first by path, 1,823 reads of oHWFlags,
// oFormats and oRcptFlags had no field.

#include "hbclass.ch"

MEMVAR oDial192, xNote192, xMark192

CLASS Dial192

   VAR nTurns INIT 0

ENDCLASS

PROCEDURE Main()

   LOCAL i

   Need192()
   Need192()
   oDial192:nTurns += 5

   FOR i := 1 TO 2
      DO CASE
      CASE i == 1
         PUBLIC xNote192 := "first"
      OTHERWISE
         xNote192 += " and second"
      ENDCASE
   NEXT

   BEGIN SEQUENCE
      PUBLIC xMark192 := 7
   END SEQUENCE

   Show192()

   RETURN

PROCEDURE Need192()

   IF !( Type( "oDial192" ) == "O" )
      PUBLIC oDial192 := Dial192():New()
   ENDIF
   oDial192:nTurns++

   RETURN

PROCEDURE Show192()

   ? oDial192:nTurns, xNote192, xMark192

   RETURN
