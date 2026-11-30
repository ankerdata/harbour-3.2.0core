// W0051: `@Name()` of a function this build does not define. The emitter
// names a function it knows through nameof(), which the C# compiler
// checks; one it does not know is a string FuncPtr() looks up when the
// line runs, and throws on. The scan says so. A line marked "fires"
// warns once, and no other line may.

FUNCTION Run51() AS INTEGER
   LOCAL aCalls := {}

   hb_threadStart( @Own51() )                // quiet: this file's
   hb_threadStart( @Hidden51() )             // quiet: this file's STATIC
   AAdd( aCalls, @Upper() )                  // quiet: the runtime's
   AAdd( aCalls, @hb_threadStart() )         // quiet: the runtime's
   hb_threadStart( @HarbourOnly51() )        // fires
   AAdd( aCalls, @Gone51() )                 // fires
   aCalls := { @Own51(), @AlsoGone51() }     // fires
RETURN Len( aCalls )

FUNCTION Own51() AS INTEGER
RETURN 1

STATIC FUNCTION Hidden51() AS INTEGER
RETURN 2

// What the C# build has not: the reference above is to nothing
#ifndef __HB_TRANSPILER__
FUNCTION HarbourOnly51() AS INTEGER
RETURN 3
#endif
