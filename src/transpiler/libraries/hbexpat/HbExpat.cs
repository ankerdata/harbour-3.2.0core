// HbExpat — the hbexpat contrib library (contrib/hbexpat/hbexpat.hbx) for
// transpiled Harbour code. The emitter writes `HbExpat.<name>(...)` for
// every name that .hbx lists. Real implementations go here; HbExpat.Stubs.cs
// holds NotImplementedException stubs for the rest the application calls
// (scripts/gen_library_stubs.py in easipos-transpiled).
//
// The parser is .NET's (System.Xml), not expat: what hbexpat's callers see
// is kept, the handlers and their arguments, the status of XML_Parse(), a
// line number and one of expat's error codes with its text. What EasiPOS
// uses (xmltohash.prg): XML_ParserCreate(), XML_SetUserData(),
// XML_SetElementHandler(), XML_SetCharacterDataHandler(), XML_Parse(),
// XML_GetErrorCode(), XML_GetCurrentLineNumber(), XML_ErrorString().
//
// As expat without namespace processing: an element and an attribute have
// the name as written (`ns:name`), and `xmlns` attributes are attributes.
// A DOCTYPE is skipped, nothing outside the text is ever read.

using System.Text;
using System.Xml;

// A parser (the pointer XML_ParserCreate() answers)
public sealed class HbExpatParser
{
    internal object? xUserData;
    internal object? bStart, bEnd, bData;
    internal StringBuilder cPending = new StringBuilder();
    internal long nErrorCode;
    internal long nLine = 1;
    internal long nColumn;
    internal bool fDone;
}

public static partial class HbExpat
{
    // expat's XML_Error, the ones a .NET parse error is told apart as
    const long ERROR_NONE = 0, ERROR_SYNTAX = 2, ERROR_NO_ELEMENTS = 3, ERROR_INVALID_TOKEN = 4,
               ERROR_TAG_MISMATCH = 7, ERROR_DUPLICATE_ATTRIBUTE = 8, ERROR_JUNK_AFTER_DOC_ELEMENT = 9,
               ERROR_UNDEFINED_ENTITY = 11, ERROR_FINISHED = 36;
    const long STATUS_ERROR = 0, STATUS_OK = 1;

    // XML_ParserCreate( [<cEncoding>] ) -> pParser. The text is .NET's
    // already, so an encoding is not asked for.
    public static HbExpatParser XML_ParserCreate(object? cEncoding = null) => new HbExpatParser();

    // XML_ParserFree( <pParser> ): the collector's
    public static void XML_ParserFree(object? pParser) { }

    // XML_SetUserData( <pParser>, <xData> ): the first argument of every handler
    public static void XML_SetUserData(HbExpatParser pParser, object? xData) => pParser.xUserData = xData;

    public static dynamic XML_GetUserData(HbExpatParser pParser) => pParser.xUserData;

    // XML_SetElementHandler( <pParser>, <bStart>, <bEnd> ):
    // bStart( xUserData, cName, aAttributes ), an attribute { cName, cValue }
    // (HB_XML_ATTR_cName, HB_XML_ATTR_cValue); bEnd( xUserData, cName )
    public static void XML_SetElementHandler(HbExpatParser pParser, object? bStart, object? bEnd)
    {
        pParser.bStart = bStart;
        pParser.bEnd = bEnd;
    }

    public static void XML_SetStartElementHandler(HbExpatParser pParser, object? bStart) => pParser.bStart = bStart;

    public static void XML_SetEndElementHandler(HbExpatParser pParser, object? bEnd) => pParser.bEnd = bEnd;

    // XML_SetCharacterDataHandler( <pParser>, <bData> ): bData( xUserData, cData ),
    // for the text inside the document element, white space included, a
    // piece at a time
    public static void XML_SetCharacterDataHandler(HbExpatParser pParser, object? bData) => pParser.bData = bData;

    // XML_Parse( <pParser>, <cData>, [<lIsFinal>] ) -> HB_XML_STATUS_OK | _ERROR.
    // The pieces are kept until the final one and parsed together: a handler
    // is called then, not as its piece arrives.
    public static long XML_Parse(HbExpatParser pParser, object? cData = null, object? lIsFinal = null)
    {
        if (pParser.fDone)
        {
            pParser.nErrorCode = ERROR_FINISHED;
            return STATUS_ERROR;
        }
        if (cData is string cText)
            pParser.cPending.Append(cText);
        if (lIsFinal is not true)
            return STATUS_OK;

        pParser.fDone = true;
        return ParseAll(pParser, pParser.cPending.ToString()) ? STATUS_OK : STATUS_ERROR;
    }

    static bool ParseAll(HbExpatParser pParser, string cXml)
    {
        bool fRoot = false, fRootClosed = false;
        long nDepth = 0;

        var oReader = new XmlTextReader(new System.IO.StringReader(cXml))
        {
            Namespaces = false,
            DtdProcessing = DtdProcessing.Ignore,
            XmlResolver = null,
            WhitespaceHandling = WhitespaceHandling.All
        };
        try
        {
            while (oReader.Read())
            {
                pParser.nLine = oReader.LineNumber;
                pParser.nColumn = oReader.LinePosition;
                switch (oReader.NodeType)
                {
                    case XmlNodeType.Element:
                    {
                        string cName = oReader.Name;
                        bool fEmpty = oReader.IsEmptyElement;
                        var aAttributes = new List<dynamic>();
                        if (oReader.MoveToFirstAttribute())
                        {
                            do
                                aAttributes.Add(new List<dynamic> { oReader.Name, oReader.Value });
                            while (oReader.MoveToNextAttribute());
                            oReader.MoveToElement();
                        }
                        fRoot = true;
                        nDepth++;
                        if (pParser.bStart != null)
                            HbRuntime.Eval(pParser.bStart, pParser.xUserData, cName, aAttributes);
                        if (fEmpty)
                        {
                            nDepth--;
                            if (pParser.bEnd != null)
                                HbRuntime.Eval(pParser.bEnd, pParser.xUserData, cName);
                        }
                        break;
                    }
                    case XmlNodeType.EndElement:
                        nDepth--;
                        if (pParser.bEnd != null)
                            HbRuntime.Eval(pParser.bEnd, pParser.xUserData, oReader.Name);
                        break;

                    case XmlNodeType.Text:
                    case XmlNodeType.CDATA:
                    case XmlNodeType.Whitespace:
                    case XmlNodeType.SignificantWhitespace:
                        // expat has no character data outside the document element
                        if (nDepth > 0 && pParser.bData != null)
                            HbRuntime.Eval(pParser.bData, pParser.xUserData, oReader.Value);
                        break;

                    case XmlNodeType.EntityReference:
                        pParser.nErrorCode = ERROR_UNDEFINED_ENTITY;
                        return false;
                }
                fRootClosed = fRoot && nDepth == 0;
            }
        }
        catch (XmlException e)
        {
            if (e.LineNumber > 0)
            {
                pParser.nLine = e.LineNumber;
                pParser.nColumn = e.LinePosition;
            }
            pParser.nErrorCode = ErrorCodeOf(e, fRoot, fRootClosed);
            return false;
        }
        finally
        {
            oReader.Close();
        }
        if (!fRoot)
        {
            pParser.nErrorCode = ERROR_NO_ELEMENTS;
            return false;
        }
        pParser.nErrorCode = ERROR_NONE;
        return true;
    }

    // expat's code for what .NET refused: by where the parse stood, and by
    // .NET's message (English in every culture) for the two it names
    static long ErrorCodeOf(XmlException e, bool fRoot, bool fRootClosed)
    {
        string cMessage = e.Message;
        if (fRootClosed)
            return ERROR_JUNK_AFTER_DOC_ELEMENT;
        if (cMessage.Contains("does not match the end tag"))
            return ERROR_TAG_MISMATCH;
        if (cMessage.Contains("duplicate attribute"))
            return ERROR_DUPLICATE_ATTRIBUTE;
        if (cMessage.Contains("Root element is missing") || cMessage.Contains("Unexpected end of file")
            || cMessage.Contains("Unexpected end of file has occurred"))
            return ERROR_NO_ELEMENTS;
        return fRoot ? ERROR_INVALID_TOKEN : ERROR_SYNTAX;
    }

    // XML_GetErrorCode( <pParser> ) -> nError (HB_XML_ERROR_*)
    public static long XML_GetErrorCode(HbExpatParser pParser) => pParser.nErrorCode;

    // XML_GetCurrentLineNumber( <pParser> ) -> nLine, from 1
    public static long XML_GetCurrentLineNumber(HbExpatParser pParser) => pParser.nLine;

    // XML_GetCurrentColumnNumber( <pParser> ) -> nColumn, from 0 as expat counts
    public static long XML_GetCurrentColumnNumber(HbExpatParser pParser) =>
        pParser.nColumn > 0 ? pParser.nColumn - 1 : 0;

    // XML_ErrorString( <nError> ) -> cText, expat's own words
    public static string XML_ErrorString(object? nError)
    {
        long nCode = nError is null ? 0 : System.Convert.ToInt64(nError);
        return nCode switch
        {
            ERROR_NONE => "",
            1 => "out of memory",
            ERROR_SYNTAX => "syntax error",
            ERROR_NO_ELEMENTS => "no element found",
            ERROR_INVALID_TOKEN => "not well-formed (invalid token)",
            5 => "unclosed token",
            6 => "partial character",
            ERROR_TAG_MISMATCH => "mismatched tag",
            ERROR_DUPLICATE_ATTRIBUTE => "duplicate attribute",
            ERROR_JUNK_AFTER_DOC_ELEMENT => "junk after document element",
            10 => "illegal parameter entity reference",
            ERROR_UNDEFINED_ENTITY => "undefined entity",
            ERROR_FINISHED => "parsing finished",
            _ => ""
        };
    }
}
