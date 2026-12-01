// W0052: a date less a value of no known type, or such a value less a
// date. Harbour decides as the line runs: a date less a date is a number
// of days, a date less a number a date. The emitter must choose, takes
// the unknown for a number of days, and the C# fails when it is a date.
// A line marked "fires" warns once, and no other line may.

FUNCTION DateGap52( aLicence52, xWhen52 ) AS INTEGER
   LOCAL dToday := Date()
   LOCAL dIssued := SToD( "20040101" )
   LOCAL iDays := 30
   LOCAL nLeft

   nLeft := dToday - dIssued                  // quiet: two dates
   dIssued := dToday - iDays                  // quiet: a date less a number
   dIssued := dToday - 7                      // quiet
   nLeft := iDays - ( Date() - dIssued )      // quiet
   nLeft := iDays - ( Date() - aLicence52[ 2 ] )   // fires
   nLeft := dToday - xWhen52                  // fires
   nLeft := xWhen52 - dToday                  // fires
   nLeft := aLicence52[ 3 ] - aLicence52[ 2 ] // quiet: nothing says a date
RETURN nLeft
