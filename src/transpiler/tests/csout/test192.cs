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
public class Dial192 : IHbObject
{
    public decimal nTurns = 0;

}

public static partial class Program
{
    public static dynamic xNote192;
    public static dynamic xMark192;
    public static Dial192 oDial192;
    public static void Main(string[] args)
    {
        Need192();
        Need192();
        oDial192.nTurns += 5;

        for (long i = 1; i <= 2; i++)
        {
            if (i == 1)
            {
                xNote192 = "first";
            }
            else
            {
                xNote192 += " and second";
            }
        }

        try
        {
            xMark192 = 7;
        }
        catch (HbBreak)
        {
        }
        Show192();
    }

    public static void Need192()
    {
        if (!(Type("oDial192") == "O"))
        {
            oDial192 = new Dial192();
        }

        oDial192.nTurns++;
    }

    public static void Show192()
    {
        QOut(oDial192.nTurns, xNote192, xMark192);
    }
}
