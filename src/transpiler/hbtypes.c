/*
 * Harbour Transpiler - Type inference from Hungarian notation and initializers
 *
 * Infers types from three sources in priority order:
 * 1. Initializer expression type (most reliable)
 * 2. Hungarian notation prefix (developer convention)
 * 3. Fallback: "USUAL"
 *
 * For numerics, distinguishes INTEGER (long) from DECIMAL (double).
 *
 * Copyright 2026 harbour.github.io
 */

#include "hbcomp.h"
#include "hbast.h"
#include "hbfunctab.h"
#include "hbreftab.h"
#include "hbdefinemap.h"
#include "hbfieldtypes.h"
#include "hbhbxcanon.h"

/* Active reftab consulted by hb_astInferFromPrefix to resolve
   `o<ClassName>` / `so<ClassName>` variable-name patterns to the
   specific class instead of the generic OBJECT fallback. Set/cleared
   by hb_astSetPrefixReftab; hb_astPropagate save/restores across its
   own pass so nested calls (via hb_astInferExprType → child bodies)
   see the same table. Callers that don't publish a table fall through
   to the prefix-char-only behaviour. */
static PHB_REFTAB s_pPropRefTab = NULL;

void hb_astSetPrefixReftab( void * pRefTab )
{
   s_pPropRefTab = ( PHB_REFTAB ) pRefTab;
}

/* Lexically collapse `<seg>/../` and `./` from a path so warning messages
   read `/a/b/c` instead of `/a/x/../b/c` (scan/gen invoke the transpiler
   with paths like `$ROOT/../easipos/...`). Purely textual — no
   filesystem access, so it works on a path whose `..` segment doesn't
   resolve on disk. Returns a static buffer, or szPath unchanged when
   there is nothing to collapse / it is too long. */
const char * hb_strCollapsePath( const char * szPath )
{
   static char s_szBuf[ 1024 ];
   char        work[ 1024 ];
   const char * segs[ 256 ];
   int         nseg = 0, i;
   char *      p, * q, * o;
   HB_SIZE     rem;
   HB_BOOL     fAbs;

   if( ! szPath || ! strstr( szPath, ".." ) )
      return szPath;
   if( strlen( szPath ) >= sizeof( work ) )
      return szPath;
   hb_strncpy( work, szPath, sizeof( work ) - 1 );
   fAbs = ( work[ 0 ] == '/' );

   for( p = work; *p; )
   {
      while( *p == '/' )
         p++;
      if( ! *p )
         break;
      for( q = p; *q && *q != '/'; q++ )
         ;
      if( *q )
         *q++ = '\0';
      if( strcmp( p, "." ) == 0 )
         { p = q; continue; }
      if( strcmp( p, ".." ) == 0 && nseg > 0 &&
          strcmp( segs[ nseg - 1 ], ".." ) != 0 )
         { nseg--; p = q; continue; }
      if( nseg < 256 )
         segs[ nseg++ ] = p;
      p = q;
   }

   o = s_szBuf;
   rem = sizeof( s_szBuf );
   if( fAbs && rem > 1 )
      { *o++ = '/'; rem--; }
   for( i = 0; i < nseg; i++ )
   {
      HB_SIZE sl = strlen( segs[ i ] );
      if( i > 0 && rem > 1 )
         { *o++ = '/'; rem--; }
      if( sl + 1 >= rem )
         break;
      memcpy( o, segs[ i ], sl );
      o += sl;
      rem -= sl;
   }
   *o = '\0';
   return s_szBuf;
}

/*
 * Infer type from an initializer expression.
 * Returns a type string or NULL if type cannot be determined.
 */
static const char * hb_astInferFromExpr( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return NULL;

   switch( pExpr->ExprType )
   {
      case HB_ET_NUMERIC:
         return "NUMERIC";

      case HB_ET_STRING:
         return "STRING";

      case HB_ET_LOGICAL:
         return "LOGICAL";

      case HB_ET_DATE:
         return "DATE";

      case HB_ET_TIMESTAMP:
         return "TIMESTAMP";

      case HB_ET_NIL:
         return NULL;  /* NIL doesn't tell us the type */

      case HB_ET_ARRAY:
         return "ARRAY";

      case HB_ET_HASH:
      {
         /* Key-typed hash inference. The emitter maps HASHC to a
            string-keyed Dictionary and HASHN to a decimal-keyed one;
            bare HASH means "keys unknown" and is the weak, upgradeable
            member of the family (subscript usage or a key-typed
            literal may refine it later — mirrors how OBJECT upgrades
            to a concrete class). A literal with no pairs, non-literal
            keys, or mixed key types stays HASH. */
         PHB_EXPR pItem = pExpr->value.asList.pExprList;
         HB_BOOL fAllStr = HB_TRUE, fAllNum = HB_TRUE, fAny = HB_FALSE;
         while( pItem )
         {
            PHB_EXPR pVal = pItem->pNext;
            fAny = HB_TRUE;
            if( pItem->ExprType != HB_ET_STRING )
               fAllStr = HB_FALSE;
            if( pItem->ExprType != HB_ET_NUMERIC )
               fAllNum = HB_FALSE;
            if( ! pVal )
               break;
            pItem = pVal->pNext;
         }
         if( fAny && fAllStr )
            return "HASHC";
         if( fAny && fAllNum )
            return "HASHN";
         return "HASH";
      }

      case HB_ET_CODEBLOCK:
      case HB_ET_FUNREF:
         /* `@FuncName()` produces a function reference — callable via
            HbRuntime.EVAL or direct DLR dispatch. Same emit shape as
            a codeblock (both are `Func<dynamic[], dynamic>` at the
            edge, `dynamic` after hb_csTypeMap), so share the type. */
         return "BLOCK";

      case HB_ET_SELF:
         return "OBJECT";

      case HB_EO_NEGATE:
         /* Negation of a numeric — check the operand */
         if( pExpr->value.asOperator.pLeft )
            return hb_astInferFromExpr( pExpr->value.asOperator.pLeft );
         return "NUMERIC";

      case HB_ET_FUNCALL:
      {
         /* If the call target is a known HbRuntime function, its declared
            return type in hbfuncs.tab types the call. A `-` there (the C#
            method returns dynamic, void or a class) says nothing, so the
            caller's Hungarian prefix decides: `hHash := hb_HClone( h )`
            stays a hash, `nSeverity := hb_HGetDef( ... )` a number. It
            used to return USUAL, so that `oErr := ErrorNew()` would not
            become C# `object`; OBJECT is emitted as dynamic now, and the
            USUAL turned every such n/a/h local dynamic. A name the
            program defines is the program's, never HbRuntime's
            (gencsharp.c's hb_csFuncTabPrefix routes it the same way). */
         PHB_EXPR pName = pExpr->value.asFunCall.pFunName;
         if( pName && pName->ExprType == HB_ET_FUNNAME &&
             pName->value.asSymbol.name &&
             hb_funcTabPrefix( pName->value.asSymbol.name ) &&
             ! hb_refTabIsDefinedFunc( s_pPropRefTab, pName->value.asSymbol.name ) &&
             /* Min(), Max(), Abs(), Mod(): by their arguments, which the
                inference with the routine's types reads */
             ! hb_astWholeInWholeOut( pName->value.asSymbol.name ) )
            return hb_funcTabReturnType( pName->value.asSymbol.name );
         break;
      }

      case HB_ET_VARIABLE:
      {
         /* A mapped #define reference carries the exact C# type it was
            emitted with (defines_map.txt type column). Typing it here —
            the shared inference choke point — makes every path agree with
            the emitted const: an integer-valued define is INTEGER, which
            keeps it cast-free at array subscripts / HASHN keys and stops
            the INTEGER-vs-decimal W0022 against `as int` members.
            long/decimal stay NUMERIC (INTEGER emits as C# int, which
            would overflow a >Int32 bit-flag mask); string/bool map
            through. Non-define identifiers return NULL as before, so the
            caller's typeEnv / Hungarian handling is unaffected. */
         const char * szDefType = pExpr->value.asSymbol.name
            ? hb_defineMapLookupType( pExpr->value.asSymbol.name ) : NULL;
         if( szDefType )
         {
            if( hb_stricmp( szDefType, "int" ) == 0 ||
                hb_stricmp( szDefType, "long" ) == 0 )
               /* single integral tier — INTEGER emits C# long, so
                  >Int32 bit-flag masks are integral too now */
               return "INTEGER";
            if( hb_stricmp( szDefType, "string" ) == 0 )
               return "STRING";
            if( hb_stricmp( szDefType, "bool" ) == 0 )
               return "LOGICAL";
            return "NUMERIC";   /* decimal */
         }
         break;
      }

      default:
         break;
   }

   return NULL;
}

/*
 * Infer type from Hungarian notation prefix.
 * Looks at the first lowercase letter of the variable name.
 * Returns a type string or NULL if no recognized prefix.
 *
 * Prefixes:
 *   n  -> NUMERIC
 *   i  -> INTEGER (C# long: a whole number, said so by the name)
 *   c  -> STRING
 *   l  -> LOGICAL
 *   a  -> ARRAY
 *   o  -> OBJECT
 *   d  -> DATE
 *   hc -> HASH, keyed by strings; a bare h is taken the same
 *         (hb_astHashNameKeys)
 *   hn -> HASHN (keyed by numbers: a two-letter prefix, see
 *         hb_astInferFromPrefix)
 *   b  -> BLOCK
 *   t  -> TIMESTAMP
 *   x  -> USUAL (explicitly variant)
 */
static const char * hb_astTypeForPrefixChar( char c )
{
   switch( c )
   {
      case 'n': return "NUMERIC";
      case 'i': return "INTEGER";
      case 'c': return "STRING";
      case 'l': return "LOGICAL";
      case 'a': return "ARRAY";
      case 'o': return "OBJECT";
      case 'd': return "DATE";
      case 'h': return "HASH";
      case 'b': return "BLOCK";
      case 't': return "TIMESTAMP";
      case 'x': return "USUAL";
      /* `p<X>`: a handle. One whose name ends in a kind the runtime has
         a class for is that class (hb_astHandleNameType); any other is
         opaque, which BLOCK's C# `dynamic` holds. */
      case 'p': return "BLOCK";
      /* `f<X>` — function pointer / `@FuncName()` reference. Same C#
         shape as a code block (`Func<dynamic[], dynamic>` or just
         `dynamic` after typeMap). */
      case 'f': return "BLOCK";
   }
   return NULL;
}

/* ================================================================
 * Type-insufficiency audit sink (--type-audit=<path>)
 *
 * Emitters throughout the inference passes report every silent type
 * fallback here as a TSV row: category, file, line, symbol, detail,
 * suggested fix. Rows are deduped on (category, file, line, symbol)
 * for the process lifetime; the file is opened lazily in append mode
 * so per-file transpiler invocations accumulate into one report.
 * ================================================================ */
static char   s_szAuditPath[ 1024 ] = "";
static FILE * s_pAuditFile = NULL;

#define HB_AUDIT_DEDUP 4096
static struct { char szKey[ 192 ]; } s_aAuditSeen[ HB_AUDIT_DEDUP ];
static int s_iAuditSeen = 0;
static HB_BOOL s_fAuditCensus = HB_FALSE;   /* hb_auditCensus() is writing */

void hb_auditSetPath( const char * szPath )
{
   if( szPath )
      hb_strncpy( s_szAuditPath, szPath, sizeof( s_szAuditPath ) - 1 );
}

HB_BOOL hb_auditActive( void )
{
   return s_szAuditPath[ 0 ] != '\0';
}

void hb_auditEmit( const char * szCat, const char * szFile, int iLine,
                   const char * szSymbol, const char * szDetail,
                   const char * szFix )
{
   char szKey[ 192 ];
   int  i;

   if( ! hb_auditActive() || ! szCat )
      return;
   if( ! s_fAuditCensus )
   {
      hb_snprintf( szKey, sizeof( szKey ), "%s|%s|%d|%s",
                   szCat, szFile ? szFile : "?", iLine,
                   szSymbol ? szSymbol : "?" );
      for( i = 0; i < s_iAuditSeen; i++ )
         if( strcmp( s_aAuditSeen[ i ].szKey, szKey ) == 0 )
            return;
      if( s_iAuditSeen < HB_AUDIT_DEDUP )
         hb_strncpy( s_aAuditSeen[ s_iAuditSeen++ ].szKey, szKey,
                     sizeof( s_aAuditSeen[ 0 ].szKey ) - 1 );
   }
   if( ! s_pAuditFile )
   {
      s_pAuditFile = hb_fopen( s_szAuditPath, "a" );
      if( ! s_pAuditFile )
         return;
      /* Fresh file — write the self-describing header. Appending
         invocations (one per source file) land mid-file and skip it.

         Seek to the end first: ftell() on a stream just opened in
         append mode is implementation-defined. glibc positions at
         end-of-file so the size comes back non-zero, but MSVC reports
         0 until the first write — which made every one of the ~250
         invocations re-emit the 41-line header, burying the 1803 data
         rows under 10k lines of repeated comment. */
      fseek( s_pAuditFile, 0, SEEK_END );
      if( ftell( s_pAuditFile ) == 0 )
         fprintf( s_pAuditFile,
"# Harbour transpiler type-insufficiency audit (--type-audit)\n"
"# Columns: CATEGORY <TAB> FILE <TAB> LINE <TAB> SYMBOL <TAB> DETAIL <TAB> SUGGESTED-FIX\n"
"#\n"
"# Categories (transpiler-emitted):\n"
"#   RET-SENTINEL  a function's RETURN statements mix types (or mix a typed\n"
"#                 branch with an uninferrable one), so its return degrades\n"
"#                 to USUAL/dynamic and poisons every caller's inference.\n"
"#                 Fix: return NIL for 'no result' (NIL carries no type and\n"
"#                 does not degrade), or split the function.\n"
"#   W0022-USUAL   call sites disagree on a parameter's type; the slot was\n"
"#                 downgraded to USUAL (mirrors the W0022 warning).\n"
"#                 Fix: reconcile the call sites, or accept the dynamic slot.\n"
"#   HASH-WEAK     a hash whose key type never resolved — emitted string-keyed\n"
"#                 on faith. Fine if it IS string-keyed; a numeric-keyed hash\n"
"#                 needs key evidence (key-typed literal or typed subscript).\n"
"#   VAR-UNTYPED   a class VAR/DATA member with no AS clause and no typed\n"
"#                 initializer — emits as dynamic, so every send through it\n"
"#                 is unchecked dynamic dispatch (the CS1061 feed).\n"
"#                 Fix: AS clause or a typed INIT.\n"
"#   NAME-CONTRACT a variable/parameter whose name claims one type while the\n"
"#                 evidence says another (aLine receiving ':nType' sends holds\n"
"#                 an object; a param name disagreeing with its converged\n"
"#                 slot). Fix: rename per the soft-typing convention.\n"
"#   TYPED-VIEW    a discriminant branch (oVar:nType == CONST) whose body\n"
"#                 sends N messages to the still-dynamic oVar. Fix: a\n"
"#                 branch-local typed view — `local o<Class>` assigned from\n"
"#                 oVar at the branch top — turns the accesses into\n"
"#                 compile-checked members via name-matches-class.\n"
"#   INT-CONFLICT  a numeric used as an array/hash index (looks like an int)\n"
"#                 but disqualified from C# int emission: 'hard' = division /\n"
"#                 fractional value (also fires warning W0026); 'soft' = a\n"
"#                 non-integral assignment or @by-ref pass (audit-only).\n"
"#                 Fix: wrap the disqualifying expression with int(), or\n"
"#                 accept decimal. Clean candidates emit as int silently.\n"
"#   ORM-WIDEN     a whole-number ORM field (long in C#) read into an `n`\n"
"#                 local that stays decimal and is given only whole numbers,\n"
"#                 or passed to an `n` parameter typed NUMERIC. Fix: an `i`\n"
"#                 name (scripts/rename_locals.py).\n"
"#   WHOLE-N       an `n` local every write to which is a whole number,\n"
"#                 never passed by @. Fix: an `i` name (rename_locals.py).\n"
"#   WHOLE-N-TYPED an `n` local the scan has already made a whole number, a\n"
"#                 long in C#: the type is right and the name is not. Fix: an\n"
"#                 `i` name; the C# does not change.\n"
"#   WHOLE-N-BLOCKED  an `n` local given a whole number and no fraction, but\n"
"#                 one value the scan cannot prove whole: that value, the\n"
"#                 source fix to make (AS INTEGER, IntVal(), an `i` name).\n"
"#   LIST-STRING   an undeclared `a` local every element put into which is a\n"
"#                 string. Fix: an `ac` name, a List<string> (C12).\n"
"#   LIST-CLASS    an undeclared `a` local every element put into which is an\n"
"#                 object of one class or its subclasses. Fix: AS ARRAY OF\n"
"#                 CLASS X.\n"
"#   LIST-INTEGER  an undeclared `a` local every element put into which is a\n"
"#                 whole number. Fix: an `ai` name, a List<long>.\n"
"#   LIST-BLOCKED  an `a` local given strings, one class or whole numbers,\n"
"#                 and one value the scan cannot prove: that value, the\n"
"#                 source fix to make.\n"
"#   LIST-ESCAPES  an `a` local given strings or whole numbers, and put where\n"
"#                 C# holds it as dynamic (an array literal, a hash, another\n"
"#                 array, an element, member or parameter of no known type):\n"
"#                 as a List<string> or List<long> it would reach the\n"
"#                 List<dynamic> a plain array is read back into, and throw.\n"
"#                 Fix: type where it goes first.\n"
"#   NARROW-ARG    a decimal passed to a whole-number (`i`) parameter: the\n"
"#                 call casts it to long, and a fraction it holds is lost\n"
"#                 without a word. Fix: an i name, Int() or Round( x, 0 ) at\n"
"#                 the caller, or the parameter is no whole number. A Round()\n"
"#                 to no decimals (or fewer) is whole in all three NARROW\n"
"#                 rows: C#'s cast of it loses nothing.\n"
"#   NARROW-RET    a decimal returned from a function declared AS INTEGER,\n"
"#                 cast to long the same way.\n"
"#   NARROW-ASSIGN a decimal written into a whole-number (`i`) local, static\n"
"#                 or parameter, by := or a compound assignment: cast to\n"
"#                 long the same way. Fix: the value whole at its source\n"
"#                 (IntVal(), Int(), an i name), or the name is an n name.\n"
"#   LIST-SLOT     a typed list (a List<string>, List<long> or List<decimal>)\n"
"#                 or a record put into an element of a plain array or a\n"
"#                 hash's value, a dynamic slot: read back as a plain\n"
"#                 array, it throws.\n"
"#                 Fix: check every reader takes it element by element, or\n"
"#                 type the container.\n"
"#   HASH-ANY      a variable that is a hash by its name or declaration,\n"
"#                 given a value of no known type (an element of a plain\n"
"#                 array, an untyped member's or parameter's value): C#\n"
"#                 converts it to a dictionary at run time, and a shape in\n"
"#                 it throws. Fix: type where the value comes from, or\n"
"#                 declare the variable AS SHAPE.\n"
"#   A-LOCAL       what each undeclared `a` local holds; audit.py moves the\n"
"#                 rows to a-locals.tsv.\n"
"#   EXACT-BLANKS  a string !=, <>, <, <=, >, >= or AScan() with a side that\n"
"#                 may carry trailing blanks (padded, or unknown; the ORM\n"
"#                 trims the fields it reads):\n"
"#                 SET EXACT ON makes Harbour ignore them, C# does not.\n"
"#                 Fix: RTrim() that side; !Empty( x ) for x != \"\".\n"
"#   N-LOCAL, N-PARAM, N-ARG, N-DYNSEND  what each `n` local, parameter and\n"
"#                 call is given; audit.py moves them to n-locals.tsv and\n"
"#                 whole-params.tsv (WHOLE-N-PARAM: a parameter every call\n"
"#                 passes a whole number).\n"
"#   DEC-FIELD-WRITE  a write to a field declared with decimals, and the kind\n"
"#                 of value it writes; audit.py moves these rows to\n"
"#                 decimal-fields.tsv, one verdict per field (plan E21).\n"
"#\n"
"# Categories (added by scripts/audit.sh from reftab.tab):\n"
"#   REF-UNTYPED   a by-ref (@) parameter slot typed USUAL/dynamic — C# ref\n"
"#                 needs exact type identity with the caller's local (the\n"
"#                 CS1620 feed). Fix: AS type on the parameter.\n"
"#   PARAM-OBJECT  an o-prefixed parameter stuck at generic OBJECT after\n"
"#                 convergence — receivers dispatch dynamically. Fix:\n"
"#                 AS CLASS, or constructor-typed callers.\n"
"#\n" );
   }
   fprintf( s_pAuditFile, "%s\t%s\t%d\t%s\t%s\t%s\n",
            szCat,
            szFile ? hb_strCollapsePath( szFile ) : "?",
            iLine,
            szSymbol ? szSymbol : "?",
            szDetail ? szDetail : "",
            szFix ? szFix : "" );
   fflush( s_pAuditFile );
}

/* A row audit.py reads and moves out of the leaderboard, written as it
   comes: there are many, and audit.py drops the repeats itself. */
static void hb_auditCensus( const char * szCat, const char * szFile, int iLine,
                            const char * szSymbol, const char * szDetail )
{
   s_fAuditCensus = HB_TRUE;
   hb_auditEmit( szCat, szFile, iLine, szSymbol, szDetail, "" );
   s_fAuditCensus = HB_FALSE;
}

/* ---- INT-candidate tracking (per function) ----
   A NUMERIC variable used in index position (array subscript, hash
   key, FOR variable) is a candidate for C# `int` emission. Two
   disqualifier severities:
     - fNonIntHard (division operand, fractional literal): Harbour
       n/2 = 1.5 vs C# int/int truncation — the variable stays
       decimal and, when index-used, earns a W0026 pointing at the
       disqualifying site so the source can be fixed (Alex's rule:
       no silent demotion of something that looks like an int).
     - fNonIntSoft (non-integral assignment RHS, passed by @): keeps
       the variable decimal but only surfaces in the --type-audit
       (INT-CONFLICT) — warning on these would flood the scan gate.
   Clean index-used candidates upgrade to INTEGER after Pass 2 and
   emit as C# int. Reset per hb_astPropagate run. */
#define HB_AUDIT_MAXCAND 256
static struct
{
   const char * szName;
   int          iLine;
   HB_BOOL      fIndexUsed;
   HB_BOOL      fSinkUsed;    /* value flows into an INTEGER sink (member/field/param) */
   HB_BOOL      fNonIntHard;
   HB_BOOL      fNonIntSoft;
   int          iNonIntLine;
} s_aIntCand[ HB_AUDIT_MAXCAND ];
static int s_iIntCand = 0;

#define HB_INT_MARK_INDEX 1
#define HB_INT_MARK_HARD  2
#define HB_INT_MARK_SOFT  3
#define HB_INT_MARK_SINK  4

static void hb_auditIntMark( const char * szName, int iLine, int iKind )
{
   int i;
   if( ! szName )
      return;
   for( i = 0; i < s_iIntCand; i++ )
      if( hb_stricmp( s_aIntCand[ i ].szName, szName ) == 0 )
         break;
   if( i == s_iIntCand )
   {
      if( s_iIntCand >= HB_AUDIT_MAXCAND )
         return;
      s_aIntCand[ s_iIntCand ].szName = szName;
      s_aIntCand[ s_iIntCand ].iLine = iLine;
      s_aIntCand[ s_iIntCand ].fIndexUsed = HB_FALSE;
      s_aIntCand[ s_iIntCand ].fSinkUsed = HB_FALSE;
      s_aIntCand[ s_iIntCand ].fNonIntHard = HB_FALSE;
      s_aIntCand[ s_iIntCand ].fNonIntSoft = HB_FALSE;
      s_aIntCand[ s_iIntCand ].iNonIntLine = 0;
      s_iIntCand++;
   }
   if( iKind == HB_INT_MARK_INDEX )
      s_aIntCand[ i ].fIndexUsed = HB_TRUE;
   else if( iKind == HB_INT_MARK_SINK )
      s_aIntCand[ i ].fSinkUsed = HB_TRUE;
   else if( ! s_aIntCand[ i ].fNonIntHard && ! s_aIntCand[ i ].fNonIntSoft )
      s_aIntCand[ i ].iNonIntLine = iLine;
   if( iKind == HB_INT_MARK_HARD )
      s_aIntCand[ i ].fNonIntHard = HB_TRUE;
   else if( iKind == HB_INT_MARK_SOFT )
      s_aIntCand[ i ].fNonIntSoft = HB_TRUE;
}

/* ---- HASH key-type family ----
   "HASH" (keys unknown — weak), "HASHC" (string keys), "HASHN"
   (numeric keys). See hbast.h. */
HB_BOOL hb_astIsHashFamily( const char * szType )
{
   return szType && (
      hb_stricmp( szType, "HASH"  ) == 0 ||
      ( hb_strnicmp( szType, "HASHC", 5 ) == 0 &&
        ( szType[ 5 ] == '\0' || szType[ 5 ] == '<' ) ) ||
      ( hb_strnicmp( szType, "HASHN", 5 ) == 0 &&
        ( szType[ 5 ] == '\0' || szType[ 5 ] == '<' ) ) );
}

/* 'C' for a hash keyed by strings (HASHC, HASHC<T>), 'N' by whole
   numbers (HASHN, HASHN<T>), 0 for a weak HASH or anything else */
int hb_astHashKeyKind( const char * szType )
{
   if( ! hb_astIsHashFamily( szType ) || hb_stricmp( szType, "HASH" ) == 0 )
      return 0;
   return ( szType[ 4 ] == 'N' || szType[ 4 ] == 'n' ) ? 'N' : 'C';
}

static const char * hb_astIntern( const char * szText, HB_SIZE nLen );  /* fwd */

/* T of HASHC<T> / HASHN<T>, or NULL: the values' type when the hash
   declared one (`AS HASH OF …`), dynamic otherwise */
const char * hb_astHashValueType( const char * szType )
{
   HB_SIZE nLen;
   if( ! hb_astIsHashFamily( szType ) || szType[ 5 ] != '<' )
      return NULL;
   nLen = strlen( szType );
   if( nLen < 8 || szType[ nLen - 1 ] != '>' )
      return NULL;
   return hb_astIntern( szType + 6, nLen - 7 );
}

const char * hb_astHashFamilyMerge( const char * szA, const char * szB )
{
   if( ! hb_astIsHashFamily( szA ) || ! hb_astIsHashFamily( szB ) )
      return NULL;
   if( hb_stricmp( szA, szB ) == 0 )
      return szA;
   if( hb_stricmp( szA, "HASH" ) == 0 )
      return szB;             /* weak yields to the key-typed member */
   if( hb_stricmp( szB, "HASH" ) == 0 )
      return szA;
   return NULL;               /* HASHC vs HASHN, or typed values against
                                 dynamic ones or another type: a real
                                 conflict, two C# dictionary types */
}

/* ---- Declared types (`AS CLASS X`, `AS ARRAY OF …`) ----
   An array type is ARRAY, or ARRAY<T> where a declaration gave its
   elements a type: storage stays List<dynamic>, a read of an element is
   T. The element type lives only where the source declared it; into
   anything undeclared (an assignment, an argument to an undeclared
   parameter, the RETURN of an undeclared function) an ARRAY<T> is plain
   ARRAY again (hb_astUndeclared), or one later assignment of an untyped
   array would leave a name claiming T. */
HB_BOOL hb_astIsArrayType( const char * szType )
{
   return szType && ( ( hb_strnicmp( szType, "ARRAY", 5 ) == 0 &&
                        ( szType[ 5 ] == '\0' || szType[ 5 ] == '<' ) ) ||
                      hb_astIsFixedType( szType ) );
}

/* FIXED<T> (plan C12): an array fixed in length, so a C# T[] where
   ARRAY<T> is a List<dynamic>; an array type in every other respect */
HB_BOOL hb_astIsFixedType( const char * szType )
{
   return szType && hb_strnicmp( szType, "FIXED<", 6 ) == 0;
}

/* ARRAY<STRING>, ARRAY<INTEGER>, ARRAY<NUMERIC>, ARRAY<LOGICAL>, ARRAY<X>
   of a record X, or ARRAY<T> of such a T: a C# List<string>, List<long>,
   List<decimal>, List<bool>, List<X> or a List of those, so the C# checks what is put in and read
   out (plan C12). X is also a class of the program
   (hb_refTabIsListClass): a List<Child> is no List<Parent>, so a list is
   declared the class its users agree on. NIL in a List<string> or a
   List<X> is null;
   a List<long>, a List<decimal> or a List<bool> cannot hold it
   (hb_astIsValueList). */
HB_BOOL hb_astIsTypedList( const char * szType )
{
   const char * szElem;
   if( ! szType || hb_strnicmp( szType, "ARRAY<", 6 ) != 0 )
      return HB_FALSE;
   szElem = hb_astArrayElemType( szType );
   return szElem && ( hb_stricmp( szElem, "STRING" ) == 0 ||
                      hb_stricmp( szElem, "CHARACTER" ) == 0 ||
                      hb_stricmp( szElem, "INTEGER" ) == 0 ||
                      hb_stricmp( szElem, "NUMERIC" ) == 0 ||
                      hb_stricmp( szElem, "LOGICAL" ) == 0 ||
                      hb_astIsTypedList( szElem ) ||
                      hb_astIsRecordType( s_pPropRefTab, szElem ) ||
                      hb_astIsShapeType( s_pPropRefTab, szElem ) ||
                      strcmp( szElem, "HbShape" ) == 0 ||
                      ( s_pPropRefTab && ! hb_astIsArrayType( szElem ) &&
                        hb_refTabIsListClass( ( PHB_REFTAB ) s_pPropRefTab, szElem ) ) );
}

/* A typed list whose elements are a C# value type (List<long>,
   List<decimal>), where NIL cannot go */
static HB_BOOL hb_astIsValueList( const char * szType )
{
   const char * szElem = hb_astIsTypedList( szType ) ? hb_astArrayElemType( szType ) : NULL;
   return szElem && ( hb_stricmp( szElem, "INTEGER" ) == 0 ||
                      hb_stricmp( szElem, "NUMERIC" ) == 0 ||
                      hb_stricmp( szElem, "LOGICAL" ) == 0 );
}

/* A List<long>, which takes no decimal */
static HB_BOOL hb_astIsWholeList( const char * szType )
{
   const char * szElem = hb_astIsTypedList( szType ) ? hb_astArrayElemType( szType ) : NULL;
   return szElem && hb_stricmp( szElem, "INTEGER" ) == 0;
}

/* A value list's C# type, for a message */
static const char * hb_astValueListCs( const char * szType )
{
   const char * szElem = hb_astArrayElemType( szType );
   if( szElem && hb_stricmp( szElem, "LOGICAL" ) == 0 )
      return "List<bool>";
   return hb_astIsWholeList( szType ) ? "List<long>" : "List<decimal>";
}

/* The array a name declares, its prefix being Hungarian for arrays: `an`,
   `ai`, `ac` or `al` before a capital, a static's `san`, `sai`, `sac` or
   `sal`, is an array of numbers, of whole numbers, of strings or of
   logicals, as `AS ARRAY OF NUMERIC`, `INTEGER`, `CHARACTER` or `LOGICAL`
   declares one; NULL for any other name */
const char * hb_astArrayNameType( const char * szName )
{
   const char * p = szName;
   if( ! p )
      return NULL;
   if( p[ 0 ] == 's' && p[ 1 ] == 'a' )
      p++;
   if( p[ 0 ] != 'a' || ! p[ 1 ] || p[ 2 ] < 'A' || p[ 2 ] > 'Z' )
      return NULL;
   switch( p[ 1 ] )
   {
      case 'n': return "ARRAY<NUMERIC>";
      case 'i': return "ARRAY<INTEGER>";
      case 'c': return "ARRAY<STRING>";
      case 'l': return "ARRAY<LOGICAL>";
   }
   return NULL;
}

/* An array whose C# type is its own (a T[], a List<string>), not the
   List<dynamic> every other array shares: it stays itself wherever it
   goes, as a record does */
HB_BOOL hb_astIsTypedStorage( const char * szType )
{
   return hb_astIsFixedType( szType ) || hb_astIsTypedList( szType );
}

/* Whether pExpr is `Array( n )`, one dimension, going into the typed list
   szType (a list of strings or numbers, not of lists): the generator
   makes it that list, n blanks of its element type (ArrayOf<T>()), where
   Harbour's are NIL until filled */
HB_BOOL hb_astIsArrayOfCall( PHB_EXPR pExpr, const char * szType )
{
   PHB_EXPR pParms;
   if( ! pExpr || ! szType || pExpr->ExprType != HB_ET_FUNCALL ||
       ! pExpr->value.asFunCall.pFunName ||
       pExpr->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME ||
       hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "ARRAY" ) != 0 ||
       ! hb_astIsTypedList( szType ) || hb_astIsArrayType( hb_astArrayElemType( szType ) ) )
      return HB_FALSE;
   pParms = pExpr->value.asFunCall.pParms;
   if( pParms && ( pParms->ExprType == HB_ET_LIST || pParms->ExprType == HB_ET_ARGLIST ) )
      pParms = pParms->value.asList.pExprList;
   return pParms && pParms->ExprType != HB_ET_NONE && ! pParms->pNext;
}

/* One copy of each type string built here, for the life of the run. */
static const char * hb_astIntern( const char * szText, HB_SIZE nLen )
{
   static char * s_aPool[ 2048 ];
   static int    s_nPool = 0;
   int i;

   for( i = 0; i < s_nPool; i++ )
      if( strlen( s_aPool[ i ] ) == nLen && memcmp( s_aPool[ i ], szText, nLen ) == 0 )
         return s_aPool[ i ];
   if( s_nPool >= ( int ) HB_SIZEOFARRAY( s_aPool ) )
   {
      fprintf( stderr, "hbtranspiler: fatal: more than %d declared types. "
               "Raise the pool in hbtypes.c (hb_astIntern).\n",
               ( int ) HB_SIZEOFARRAY( s_aPool ) );
      exit( 1 );
   }
   s_aPool[ s_nPool ] = ( char * ) hb_xgrab( nLen + 1 );
   memcpy( s_aPool[ s_nPool ], szText, nLen );
   s_aPool[ s_nPool ][ nLen ] = '\0';
   return s_aPool[ s_nPool++ ];
}

/* T of ARRAY<T> or FIXED<T>, or NULL */
const char * hb_astArrayElemType( const char * szType )
{
   HB_SIZE nLen;
   if( ! szType || ( hb_strnicmp( szType, "ARRAY<", 6 ) != 0 &&
                     hb_strnicmp( szType, "FIXED<", 6 ) != 0 ) )
      return NULL;
   nLen = strlen( szType );
   if( nLen < 8 || szType[ nLen - 1 ] != '>' )
      return NULL;
   return hb_astIntern( szType + 6, nLen - 7 );
}

/* An ARRAY<T> going somewhere undeclared is an ARRAY. A FIXED<T> or a
   typed list stays one, as a record stays itself: a C# array, a
   List<string> or a record class is what the value is, wherever it goes
   (plan C12). */
static const char * hb_astUndeclared( const char * szType )
{
   return hb_astArrayElemType( szType ) && ! hb_astIsTypedStorage( szType ) ?
          "ARRAY" : szType;
}

/* A type parameter: one capital letter (no class in the corpus has a name
   so short) */
HB_BOOL hb_astIsTypeParam( const char * szType )
{
   return szType && szType[ 0 ] >= 'A' && szType[ 0 ] <= 'Z' && szType[ 1 ] == '\0';
}

/* T of ARRAY<T> when T is a type parameter, else 0 */
char hb_astTypeParamOf( const char * szType )
{
   const char * szElem;
   if( ! szType || hb_strnicmp( szType, "ARRAY<", 6 ) != 0 )
      return 0;
   szElem = hb_astArrayElemType( szType );
   return hb_astIsTypeParam( szElem ) ? szElem[ 0 ] : 0;
}

/* T of a declaration that is a type parameter, by itself (`AS T`) or as a
   list's element (`AS ARRAY OF T`); else 0 */
char hb_astTypeParamIn( const char * szType )
{
   return hb_astIsTypeParam( szType ) ? szType[ 0 ] : hb_astTypeParamOf( szType );
}

/* What an argument of type szArgType binds the T of an ARRAY<T> parameter
   to: a typed list its element type, the caller's own ARRAY<U> its U, any
   other List (a plain array, an array of a class) USUAL, as C# binds T to
   dynamic for a List<dynamic>; NULL when it says nothing (no type, not a
   List) */
const char * hb_astTypeParamArg( const char * szArgType )
{
   if( hb_astIsTypedList( szArgType ) || hb_astTypeParamOf( szArgType ) )
      return hb_astArrayElemType( szArgType );
   if( hb_astIsArrayType( szArgType ) && ! hb_astIsFixedType( szArgType ) )
      return "USUAL";
   return NULL;
}

/* A whole number literal, signed or not: what binds a T of its own to
   INTEGER, the long the emitter writes it as (`0L`) */
HB_BOOL hb_astIsWholeLiteral( PHB_EXPR pExpr )
{
   if( pExpr && pExpr->ExprType == HB_EO_NEGATE )
      pExpr = pExpr->value.asOperator.pLeft;
   return pExpr && pExpr->ExprType == HB_ET_NUMERIC &&
          pExpr->value.asNum.NumType == HB_ET_LONG;
}

/* One argument's part in its call's bindings: when the parameter is an
   ARRAY<T> and nothing bound T yet, what the argument's type says. The
   parameter's T, or 0. A literal argument is typed by the binding, so the
   caller leaves it out (szArgType NULL). */
char hb_astTypeParamBindArg( const char * szParamType, const char * szArgType,
                             const char ** aszBind )
{
   char c = hb_astTypeParamIn( szParamType );
   if( c && ! aszBind[ c - 'A' ] )
      /* a parameter that is T itself is bound by its argument's own type */
      aszBind[ c - 'A' ] = hb_astIsTypeParam( szParamType ) ? szArgType :
                           hb_astTypeParamArg( szArgType );
   return c;
}

const char * hb_astTypeParamSubst( const char * szType, const char * const * aszBind )
{
   char c = hb_astTypeParamIn( szType );
   const char * szBound;
   char szBuf[ 160 ];
   if( ! c )
      return szType;
   szBound = aszBind ? aszBind[ c - 'A' ] : NULL;
   /* T itself: what the call binds it to, any type when nothing does */
   if( hb_astIsTypeParam( szType ) )
      return szBound ? szBound : "USUAL";
   if( ! szBound || hb_stricmp( szBound, "USUAL" ) == 0 )
      return "ARRAY";
   hb_snprintf( szBuf, sizeof( szBuf ), "ARRAY<%s>", szBound );
   return hb_astIntern( szBuf, strlen( szBuf ) );
}

/* The letters (A to Z, each once) a function's parameters (the first
   nParams of its variable records, which list its locals after them; all of
   them when nParams is negative) and its return declare as type
   parameters, in szBuf (27 bytes). A method declares its own as a function
   does: the method is generic, its class is not. */
const char * hb_astFuncTypeParams( PHB_AST_NODE pFunc, int nParams, char * szBuf )
{
   PHB_HVAR pVar;
   HB_BOOL aHas[ HB_AST_TYPEPARAMS ];
   int i, n = 0;
   char c;

   szBuf[ 0 ] = '\0';
   if( ! pFunc || pFunc->type != HB_AST_FUNCTION )
      return szBuf;
   memset( aHas, 0, sizeof( aHas ) );
   for( pVar = pFunc->value.asFunc.pParams, i = 0;
        pVar && ( nParams < 0 || i < nParams ); pVar = pVar->pNext, i++ )
      if( ( c = hb_astTypeParamIn( pVar->szDeclType ) ) != 0 )
         aHas[ c - 'A' ] = HB_TRUE;
   if( ( c = hb_astTypeParamIn( pFunc->value.asFunc.szDeclType ) ) != 0 )
      aHas[ c - 'A' ] = HB_TRUE;
   for( i = 0; i < HB_AST_TYPEPARAMS; i++ )
      if( aHas[ i ] )
         szBuf[ n++ ] = ( char ) ( 'A' + i );
   szBuf[ n ] = '\0';
   return szBuf;
}

/* The type parameters of the function hb_astPropagate is working on, the
   element types hb_astDeclKnown accepts */
static char s_szTypeParams[ HB_AST_TYPEPARAMS + 1 ] = "";

static HB_BOOL hb_astIsDeclScalar( const char * szType )
{
   static const char * s_aScalars[] = { "STRING", "NUMERIC", "INTEGER", "LOGICAL",
                                        "DATE", "ARRAY", "HASH" };
   int i;
   for( i = 0; i < ( int ) HB_SIZEOFARRAY( s_aScalars ); i++ )
      if( hb_stricmp( szType, s_aScalars[ i ] ) == 0 )
         return HB_TRUE;
   return HB_FALSE;
}

/* The class a declaration names, in its definition's spelling: a reftab
   class, else an ORM model; NULL when nothing defines it. */
static const char * hb_astDeclClass( void * pRefTab, const char * szClass )
{
   const char * szCanon = NULL;
   if( pRefTab )
      szCanon = hb_refTabClassCanonName( ( PHB_REFTAB ) pRefTab, szClass );
   if( ! szCanon )
      szCanon = hb_fieldTypesModelCanon( szClass );
   return szCanon;
}

const char * hb_astDeclCanon( void * pRefTab, const char * szDecl )
{
   const char * szElem;
   if( ! szDecl )
      return NULL;
   if( ( szElem = hb_astArrayElemType( szDecl ) ) != NULL )
   {
      char szBuf[ 160 ];
      const char * szCanon = hb_astIsDeclScalar( szElem ) ? szElem :
                             hb_astDeclClass( pRefTab, szElem );
      hb_snprintf( szBuf, sizeof( szBuf ), "%s<%s>",
                   hb_astIsFixedType( szDecl ) ? "FIXED" : "ARRAY",
                   szCanon ? szCanon : szElem );
      return hb_astIntern( szBuf, strlen( szBuf ) );
   }
   if( ( szElem = hb_astHashValueType( szDecl ) ) != NULL )
   {
      /* HASHC<T> / HASHN<T>: the value type in its definition's spelling,
         an array or a record among them (hb_astDeclCanon of T) */
      char szBuf[ 160 ];
      hb_snprintf( szBuf, sizeof( szBuf ), "%.5s<%s>", szDecl,
                   hb_astDeclCanon( pRefTab, szElem ) );
      return hb_astIntern( szBuf, strlen( szBuf ) );
   }
   if( hb_astIsDeclScalar( szDecl ) )
      return szDecl;
   {
      const char * szCanon = hb_astDeclClass( pRefTab, szDecl );
      return szCanon ? szCanon : szDecl;
   }
}

/* HB_TRUE when every class the declaration names is defined (W0040). An
   ARRAY<T> of a type parameter is known as the whole declaration in a
   function that declares T, and nowhere else: nested, on a method or a
   member, T would be a class nothing defines. */
static HB_BOOL hb_astDeclKnownAt( void * pRefTab, const char * szDecl, HB_BOOL fTop )
{
   const char * szElem = hb_astArrayElemType( szDecl );
   const char * szClass;
   char c = hb_astTypeParamIn( szDecl );
   /* `AS FUNCTION Name` (FUNC<Name>): known when Name is a function the
      program defines */
   if( szDecl && strncmp( szDecl, "FUNC<", 5 ) == 0 )
   {
      char szModel[ 160 ];
      HB_SIZE n = strlen( szDecl + 5 );
      if( n < 2 || n > sizeof( szModel ) )
         return HB_FALSE;
      memcpy( szModel, szDecl + 5, n - 1 );
      szModel[ n - 1 ] = 0;
      return hb_refTabIsDefinedFunc( ( PHB_REFTAB ) pRefTab, szModel );
   }
   if( c )
      return fTop && strchr( s_szTypeParams, c ) != NULL;
   if( hb_astHashValueType( szDecl ) )
      return hb_astDeclKnownAt( pRefTab, hb_astHashValueType( szDecl ), HB_FALSE );
   if( szElem && ( hb_astArrayElemType( szElem ) || hb_astHashValueType( szElem ) ) )
      return hb_astDeclKnownAt( pRefTab, szElem, HB_FALSE );   /* nested: ARRAY OF HASH OF … */
   szClass = szElem ? szElem : szDecl;
   return ! szClass || hb_astIsDeclScalar( szClass ) || hb_astIsHashFamily( szClass ) ||
          hb_astDeclClass( pRefTab, szClass ) != NULL;
}

HB_BOOL hb_astDeclKnown( void * pRefTab, const char * szDecl )
{
   return hb_astDeclKnownAt( pRefTab, szDecl, HB_TRUE );
}

/* Records (plan C12): a class row the reftab flags R, its fields the
   row's parameters in order (hb_refTabMarkRecord). */
HB_BOOL hb_astIsRecordType( void * pRefTab, const char * szType )
{
   return pRefTab && szType && ! hb_astIsArrayType( szType ) &&
          hb_refTabIsRecord( ( PHB_REFTAB ) pRefTab, szType );
}

/* Shapes: a class row the reftab flags H, its keys the row's parameters
   in order; "HbShape" is any shape and has no keys of its own. */
HB_BOOL hb_astIsShapeType( void * pRefTab, const char * szType )
{
   return pRefTab && szType && ! hb_astIsArrayType( szType ) &&
          hb_refTabIsShape( ( PHB_REFTAB ) pRefTab, szType );
}

int hb_astShapeKeyPos( void * pRefTab, const char * szShape, const char * szKey )
{
   int n = pRefTab && szShape && szKey ?
           hb_refTabParamCount( ( PHB_REFTAB ) pRefTab, szShape ) : 0;
   int i;
   for( i = 0; i < n; i++ )
   {
      const HB_REFPARAM * pP = hb_refTabParam( ( PHB_REFTAB ) pRefTab, szShape, i );
      if( pP && pP->szName && strcmp( pP->szName, szKey ) == 0 )   /* a key is exact in its case */
         return i + 1;
   }
   return 0;
}

HB_BOOL hb_astShapeKeyOptional( void * pRefTab, const char * szShape, int iPos )
{
   const HB_REFPARAM * pP = pRefTab && szShape && iPos > 0 ?
      hb_refTabParam( ( PHB_REFTAB ) pRefTab, szShape, iPos - 1 ) : NULL;
   return pP && pP->fNilable;
}

int hb_astShapeIndexPos( void * pRefTab, const char * szShape, PHB_EXPR pIdx )
{
   while( pIdx && ( pIdx->ExprType == HB_ET_LIST || pIdx->ExprType == HB_ET_ARGLIST ) &&
          pIdx->value.asList.pExprList && ! pIdx->value.asList.pExprList->pNext )
      pIdx = pIdx->value.asList.pExprList;
   if( ! pIdx || pIdx->ExprType != HB_ET_STRING )
      return 0;
   return hb_astShapeKeyPos( pRefTab, szShape, pIdx->value.asString.string );
}

int hb_astRecordFieldCount( void * pRefTab, const char * szRecord )
{
   int n = pRefTab && szRecord ?
           hb_refTabParamCount( ( PHB_REFTAB ) pRefTab, szRecord ) : -1;
   return n < 0 ? 0 : n;
}

/* the field at iPos (1-based), as the source spells it */
const char * hb_astRecordFieldName( void * pRefTab, const char * szRecord, int iPos )
{
   const HB_REFPARAM * pP = pRefTab && szRecord && iPos > 0 ?
      hb_refTabParam( ( PHB_REFTAB ) pRefTab, szRecord, iPos - 1 ) : NULL;
   return pP && pP->szName && pP->szName[ 0 ] ? pP->szName : NULL;
}

/* the field's type; NULL when nothing is known of it */
const char * hb_astRecordFieldType( void * pRefTab, const char * szRecord, int iPos )
{
   const HB_REFPARAM * pP = pRefTab && szRecord && iPos > 0 ?
      hb_refTabParam( ( PHB_REFTAB ) pRefTab, szRecord, iPos - 1 ) : NULL;
   return pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 ? pP->szType : NULL;
}

/* The file's declarations, its #defines among them (HB_AST_PPDEFINE,
   "NAME VALUE"), for the number a `#define` subscript stands for: set per
   file by the scan (hb_astPropagate) and the emitter. */
static PHB_AST_NODE s_pFileDecls = NULL;

void hb_astSetFileDecls( PHB_AST_NODE pDecls )
{
   s_pFileDecls = pDecls;
}

static HB_BOOL hb_astFileDefineValue( const char * szName, long * plValue )
{
   PHB_AST_NODE p;
   HB_SIZE nLen = strlen( szName );

   for( p = s_pFileDecls; p; p = p->pNext )
   {
      const char * sz;
      HB_BOOL fNeg;
      long l = 0;
      if( p->type != HB_AST_PPDEFINE || ! p->value.asDefine.szDefine )
         continue;
      sz = p->value.asDefine.szDefine;
      if( hb_strnicmp( sz, szName, nLen ) != 0 ||
          ( sz[ nLen ] != ' ' && sz[ nLen ] != '\t' ) )
         continue;
      sz += nLen;
      while( *sz == ' ' || *sz == '\t' )
         sz++;
      fNeg = *sz == '-';
      if( fNeg )
         sz++;
      if( *sz < '0' || *sz > '9' )
         return HB_FALSE;
      while( *sz >= '0' && *sz <= '9' )
         l = l * 10 + ( *sz++ - '0' );
      while( *sz == ' ' || *sz == '\t' )
         sz++;
      if( *sz )
         return HB_FALSE;
      *plValue = fNeg ? -l : l;
      return HB_TRUE;
   }
   return HB_FALSE;
}

/* A constant subscript (plan C12): a whole-number literal above 0, or a
   `#define` of one (the defines map's, else this file's own, else
   directry.ch's F_NAME to F_ATTR); 0 when the subscript is anything else. */
long hb_astConstIndex( PHB_EXPR pIdx )
{
   while( pIdx && ( pIdx->ExprType == HB_ET_LIST || pIdx->ExprType == HB_ET_ARGLIST ) &&
          pIdx->value.asList.pExprList && ! pIdx->value.asList.pExprList->pNext )
      pIdx = pIdx->value.asList.pExprList;
   if( ! pIdx )
      return 0;
   if( pIdx->ExprType == HB_ET_NUMERIC )
      return pIdx->value.asNum.NumType == HB_ET_LONG && pIdx->value.asNum.val.l > 0 ?
             ( long ) pIdx->value.asNum.val.l : 0;
   if( pIdx->ExprType == HB_ET_VARIABLE && pIdx->value.asSymbol.name )
   {
      const char * szName = pIdx->value.asSymbol.name;
      const char * szValue = hb_defineMapLookupValue( szName );
      long l = 0;
      if( szValue && *szValue )
         l = atol( szValue );
      else if( ! hb_astFileDefineValue( szName, &l ) )
      {
         /* directry.ch's positions of a Directory() entry: Harbour's own
            header is in no defines map (HbRuntime.Constants.cs holds its
            constants), and the runtime's DirectoryEntry is read by them */
         static const char * s_aDirPos[] = { "F_NAME", "F_SIZE", "F_DATE", "F_TIME", "F_ATTR" };
         int i;
         l = 0;
         for( i = 0; i < 5; i++ )
            if( strcmp( szName, s_aDirPos[ i ] ) == 0 )
               l = i + 1;
      }
      return l > 0 ? l : 0;
   }
   return 0;
}

/* Definite value-type tags — the types where a disagreement between a
   call-site argument and a declared slot is a real contradiction (a
   class name vs OBJECT is just uncertainty; NUMERIC vs STRING is not). */
static HB_BOOL hb_astIsScalarTag( const char * szType )
{
   return szType && (
      hb_stricmp( szType, "NUMERIC"   ) == 0 ||
      hb_stricmp( szType, "INTEGER"   ) == 0 ||
      hb_stricmp( szType, "STRING"    ) == 0 ||
      hb_stricmp( szType, "LOGICAL"   ) == 0 ||
      hb_stricmp( szType, "DATE"      ) == 0 ||
      hb_stricmp( szType, "TIMESTAMP" ) == 0 ||
      hb_stricmp( szType, "ARRAY"     ) == 0 ||
      hb_astIsHashFamily( szType ) );
}

/* W0024/W0025 per-(line,name) dedup — defined with the W0024 machinery
   below. */
static HB_BOOL hb_astHungSeen( int iLine, const char * szName );

/* If szName follows `o<ClassName>` (or `so<ClassName>`) and the
   suffix after the prefix matches a registered class, return the
   canonical class name from the reftab. Otherwise NULL. Requires
   s_pPropRefTab to be set — outside a propagation pass we have no
   reftab to consult and the caller falls through to the generic
   OBJECT inference. */
static const char * hb_astClassFromObjectName( const char * szName )
{
   const char * szSuffix = NULL;
   if( ! s_pPropRefTab || ! szName || ! szName[ 0 ] )
      return NULL;
   if( szName[ 0 ] == 'o' &&
       szName[ 1 ] >= 'A' && szName[ 1 ] <= 'Z' )
      szSuffix = szName + 1;
   else if( szName[ 0 ] == 's' && szName[ 1 ] == 'o' &&
            szName[ 2 ] >= 'A' && szName[ 2 ] <= 'Z' )
      szSuffix = szName + 2;
   if( ! szSuffix )
      return NULL;
   /* a class of the program, else a generated ORM model (fieldtypes.tsv:
      oClerkTable is a ClerkTable). Not OrmTable or a family base: the
      generic oOrmTable holds any table, and code reads a model's own
      fields through it, which OrmTable does not declare (W0028). */
   {
      const char * szClass = hb_refTabClassCanonName( s_pPropRefTab, szSuffix );
      return szClass ? szClass : hb_fieldTypesModelCanon( szSuffix );
   }
}

/* The class an o<Class> name names - a program class or an ORM model -
   or a handle's name its kind (`pSocket`), or NULL. For the scan's
   parameter registration (hbreftab.c), which runs outside hb_astPropagate
   and so has no published reftab of its own. */
const char * hb_astObjectNameClass( void * pRefTab, const char * szName )
{
   PHB_REFTAB pSaved = s_pPropRefTab;
   const char * szClass;

   s_pPropRefTab = ( PHB_REFTAB ) pRefTab;
   szClass = hb_astClassFromObjectName( szName );
   if( ! szClass )
      szClass = hb_astHandleNameType( szName );
   s_pPropRefTab = pSaved;
   return szClass;
}

/* True when szType is exactly the class hb_astClassFromObjectName
   derives from the variable's own name. Such a type is a weak hint —
   no initializer or assignment proved it — so refinement and the
   W0024 mismatch check must treat it like the generic OBJECT it
   replaces: assignment evidence (a constructor of a different class,
   a typed function return) wins over the name. */
static HB_BOOL hb_astIsNameSeededClass( const char * szName,
                                        const char * szType )
{
   const char * szClass;
   if( ! szType )
      return HB_FALSE;
   szClass = hb_astClassFromObjectName( szName );
   return szClass != NULL && hb_stricmp( szClass, szType ) == 0;
}

/* The key type a hash's name declares (Alex, 2026-09-27 and 2026-11-18):
   'N' for `hn<X>` / `shn<X>`, a hash keyed by numbers (C# long); 'C' for
   `hc<X>` / `shc<X>`, keyed by strings, and for a bare `h<X>` / `sh<X>`,
   which says nothing of its keys and is taken as keyed by strings; 0 for
   a name that is no hash's. The name decides, as `i` decides a whole number: C# has to
   commit to a key type, and a guess from the keys the code happens to use
   went wrong wherever the key came from a macro or an `x` value
   (languages.prg's CreateLangHash). */
int hb_astHashNameKeys( const char * szName )
{
   if( ! szName )
      return 0;
   if( szName[ 0 ] == 's' && szName[ 1 ] == 'h' )
      szName++;
   if( szName[ 0 ] != 'h' )
      return 0;
   if( szName[ 1 ] == 'n' && szName[ 2 ] >= 'A' && szName[ 2 ] <= 'Z' )
      return 'N';
   if( szName[ 1 ] == 'c' && szName[ 2 ] >= 'A' && szName[ 2 ] <= 'Z' )
      return 'C';
   if( ( szName[ 1 ] >= 'A' && szName[ 1 ] <= 'Z' ) ||
       ( szName[ 1 ] >= '0' && szName[ 1 ] <= '9' ) )
      return 'C';
   return 0;
}

static HB_BOOL hb_astOrmSeen( int iLine, const char * szKey );

/* W0035: a hash used with keys its name does not declare — a number as
   the key of an `h` name, a string as the key of an `hn` one, or a hash of
   the other kind given to it. The name is the declaration, so the fix is
   the name (or the key). cKeys is the kind met: 'N' or 'C'. */
static void hb_astHashKeyCheck( const char * szName, int cKeys,
                                const char * szFile, int iLine,
                                HB_BOOL fGiven )
{
   int  iDeclared = hb_astHashNameKeys( szName );
   char szKey[ 160 ];

   if( ! iDeclared || ! cKeys || iDeclared == cKeys )
      return;
   hb_snprintf( szKey, sizeof( szKey ), "W0035:%s", szName );
   if( hb_astOrmSeen( iLine, szKey ) )
      return;
   if( fGiven )
      fprintf( stderr,
         "hbtranspiler: %s(%d): warning W0035  '%s' is given a hash keyed "
         "by %s, but its name declares one keyed by %s: a hash keyed by %s "
         "is named %s<...>\n",
         szFile ? hb_strCollapsePath( szFile ) : "?", iLine, szName,
         cKeys == 'N' ? "numbers" : "strings",
         iDeclared == 'N' ? "numbers" : "strings",
         cKeys == 'N' ? "numbers" : "strings",
         cKeys == 'N' ? "hn" : "h" );
   else
      fprintf( stderr,
         "hbtranspiler: %s(%d): warning W0035  '%s' takes %s as a key, but "
         "its name declares a hash keyed by %s: a hash keyed by %s is named "
         "%s<...>\n",
         szFile ? hb_strCollapsePath( szFile ) : "?", iLine, szName,
         cKeys == 'N' ? "a number" : "a string",
         iDeclared == 'N' ? "numbers" : "strings",
         cKeys == 'N' ? "numbers" : "strings",
         cKeys == 'N' ? "hn" : "h" );
}

/* The kind of key an index expression is: 'N', 'C', or 0 unknown. */
static int hb_astKeyKind( const char * szType )
{
   if( ! szType )
      return 0;
   if( strcmp( szType, "NUMERIC" ) == 0 || strcmp( szType, "INTEGER" ) == 0 )
      return 'N';
   if( strcmp( szType, "STRING" ) == 0 )
      return 'C';
   return 0;
}

/* The kind of hash a type is: 'N' for HASHN, 'C' for HASHC, 0 otherwise
   (a weak HASH says nothing). */
static int hb_astHashKind( const char * szType )
{
   return hb_astHashKeyKind( szType );
}

/* The name a subscript's or an assignment's target is known by: a
   variable, a file static (parsed as MEMVAR->name), or a member send. */
static const char * hb_astTargetName( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return NULL;
   if( pExpr->ExprType == HB_ET_VARIABLE || pExpr->ExprType == HB_ET_VARREF )
      return pExpr->value.asSymbol.name;
   if( pExpr->ExprType == HB_ET_ALIASVAR && pExpr->value.asAlias.pVar &&
       pExpr->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
      return pExpr->value.asAlias.pVar->value.asSymbol.name;
   if( pExpr->ExprType == HB_ET_SEND )
      return pExpr->value.asMessage.szMessage;
   return NULL;
}

/* The kinds of handle: what `AS HANDLE OF <kind>` names, the ending of a
   `p` name that says the same, and the runtime's class (hbclasses.tab). */
static const struct
{
   const char * szKind;
   const char * szEnding;
   const char * szClass;
} s_aHandleKinds[] =
{
   { "SOCKET",    "Socket", "HbSocket"    },
   { "DBCONNECTION", "DBConnection", "Sqlite3Db"   },
   { "DBSTATEMENT",  "DBStatement",  "Sqlite3Stmt" },
   { "THREAD",    "Thread", "HbThread"    },
   { "MUTEX",     "Mutex",  "HbMutex"     },
   { "MUTEX",     "Lock",   "HbMutex"     }
};

/* `AS HANDLE OF SOCKET`: the class of that kind of handle, NULL for a
   word that names none. */
const char * hb_astHandleKindClass( const char * szKind )
{
   HB_SIZE i;
   if( szKind )
      for( i = 0; i < HB_SIZEOFARRAY( s_aHandleKinds ); i++ )
         if( hb_stricmp( szKind, s_aHandleKinds[ i ].szKind ) == 0 )
            return s_aHandleKinds[ i ].szClass;
   return NULL;
}

/* The handle a name declares: a `p` name (a static's `sp`) that ends in
   a kind of handle is one, as `AS HANDLE OF` declares it: `pSocket`,
   `pPOSDBConnection`, `pInsertDBStatement`, `spServerThread`,
   `spTraceLock`. The ending is exact in its case. NULL for any other name. */
const char * hb_astHandleNameType( const char * szName )
{
   const char * szSuffix = NULL;
   HB_SIZE nLen, i;
   if( ! szName )
      return NULL;
   if( szName[ 0 ] == 'p' && szName[ 1 ] >= 'A' && szName[ 1 ] <= 'Z' )
      szSuffix = szName + 1;
   else if( szName[ 0 ] == 's' && szName[ 1 ] == 'p' &&
            szName[ 2 ] >= 'A' && szName[ 2 ] <= 'Z' )
      szSuffix = szName + 2;
   if( ! szSuffix )
      return NULL;
   nLen = strlen( szSuffix );
   for( i = 0; i < HB_SIZEOFARRAY( s_aHandleKinds ); i++ )
   {
      HB_SIZE nEnd = strlen( s_aHandleKinds[ i ].szEnding );
      if( nLen >= nEnd &&
          strcmp( szSuffix + nLen - nEnd, s_aHandleKinds[ i ].szEnding ) == 0 )
         return s_aHandleKinds[ i ].szClass;
   }
   return NULL;
}

static const char * hb_astInferFromPrefix( const char * szName )
{
   if( ! szName || ! szName[ 0 ] )
      return NULL;

   {
      const char * szHandle = hb_astHandleNameType( szName );
      if( szHandle )
         return szHandle;
   }

   /* `o<ClassName>` / `so<ClassName>` resolves to that specific class
      whenever the suffix matches a registered class — so authors who
      mark the type at the variable name (e.g. `oFcnTranLine`) get the
      static C# binding for free, no `:= FcnTranLine():New()` seed
      needed. Falls through to generic OBJECT for names that don't
      match any registered class (e.g. `oLine`, `oRow`). */
   {
      const char * szClass = hb_astClassFromObjectName( szName );
      if( szClass )
         return szClass;
   }

   /* `hn<X>` / `shn<X>`: a hash keyed by numbers (Alex, 2026-09-27).
      A plain `h<X>` is keyed by strings, the default. */
   if( hb_astHashNameKeys( szName ) == 'N' )
      return "HASHN";
   /* `hc<X>` / `shc<X>`: a hash keyed by strings, said so by the name */
   if( hb_astHashNameKeys( szName ) == 'C' )
      return "HASH";

   /* `an<X>`, `ai<X>`, `ac<X>` (and a static's `san`, `sai`, `sac`): an
      array of numbers, whole numbers or strings */
   {
      const char * szArray = hb_astArrayNameType( szName );
      if( szArray )
         return szArray;
   }

   /* The prefix is the first character, which should be lowercase.
      If the name starts with uppercase or underscore, no prefix. */
   if( szName[ 0 ] >= 'a' && szName[ 0 ] <= 'z' &&
       szName[ 1 ] != '\0' )
   {
      /* Second character should be uppercase or a digit to confirm
         this is Hungarian notation, not just a short variable name
         (e.g. `c3rdParty`, `n2ndValue`, `a3rdParty`). */
      if( ( szName[ 1 ] >= 'A' && szName[ 1 ] <= 'Z' ) ||
          ( szName[ 1 ] >= '0' && szName[ 1 ] <= '9' ) )
      {
         const char * szType = hb_astTypeForPrefixChar( szName[ 0 ] );
         if( szType )
            return szType;
      }

      /* easipos STATIC convention: `s<H>Name` — the first `s` signals
         file-scope STATIC, the second lowercase letter is the real
         Hungarian prefix (e.g. `snDrawer1Cash` = STATIC NUMERIC,
         `saFixed1Decln` = STATIC ARRAY, `soWindow` = STATIC OBJECT).
         Applied to every type — including value types (NUMERIC /
         LOGICAL / DATE / TIMESTAMP). A Harbour `:= NIL` init on a
         value-typed STATIC will produce `decimal x = null` which C#
         rejects (CS0037). That is intentional: every such site is a
         source bug — the Hungarian prefix promises a value type, the
         author should pick a real default (`:= 0`, `:= .F.`, etc.) or
         drop the init entirely. The same applies to `x := NIL` resets
         and `x == NIL` comparisons elsewhere. */
      if( szName[ 0 ] == 's' &&
          szName[ 1 ] >= 'a' && szName[ 1 ] <= 'z' &&
          szName[ 2 ] >= 'A' && szName[ 2 ] <= 'Z' )
      {
         const char * szType = hb_astTypeForPrefixChar( szName[ 1 ] );
         if( szType )
            return szType;
      }
   }

   return NULL;
}

/* Where the name says more than the initializer, the name wins: an
   o<Class> name given its class's parent (a downcast). An `i`
   name is a whole number whatever number initialises it: `local iCount :=
   0` and `local iLen := Len( a )` are INTEGER (C# long), where for any
   other name the initializer's NUMERIC wins; the emitter casts a decimal
   initializer, as for a Pass 2.5 local. An `hn` name is keyed by numbers
   whatever hash initialises it: `local hnById := { => }` is HASHN, where
   the empty literal says nothing of its keys (a literal keyed by strings
   is W0035). */
static HB_BOOL hb_astIsDowncast( const char * szTo, const char * szFrom );

static const char * hb_astNameOverInit( const char * szName,
                                        const char * szType )
{
   /* An o<Class> name initialised with its class's parent keeps its class:
      a downcast, as for an assignment (hb_astPropagateVarAs) */
   {
      const char * szNamed = hb_astClassFromObjectName( szName );
      if( szNamed && hb_astIsDowncast( szNamed, szType ) )
         return szNamed;
   }
   /* A USUAL initializer - a call whose RETURNs disagree, as flags.prg's
      TypedFlag() returns GetFlag()'s value - says the value could be
      anything, which is no evidence against a name that commits to a
      type: `local lValue := TypedFlag( cFlagName, "L" )` is declared
      `bool` (Pass 3 keeps the prefix), and a RETURN of it is LOGICAL. */
   if( szType && hb_stricmp( szType, "USUAL" ) == 0 )
   {
      const char * szPrefix = hb_astInferFromPrefix( szName );
      if( szPrefix && hb_stricmp( szPrefix, "USUAL" ) != 0 )
         return szPrefix;
      return szType;
   }
   if( szType && hb_stricmp( szType, "NUMERIC" ) == 0 )
   {
      const char * szPrefix = hb_astInferFromPrefix( szName );
      if( szPrefix && hb_stricmp( szPrefix, "INTEGER" ) == 0 )
         return szPrefix;
   }
   if( szType && hb_stricmp( szType, "HASH" ) == 0 &&
       hb_astHashNameKeys( szName ) == 'N' )
      return "HASHN";
   /* an array name (`aiIds := {}`): the list its name declares, which a
      plain array's literal says nothing against */
   if( szType && hb_stricmp( szType, "ARRAY" ) == 0 &&
       hb_astArrayNameType( szName ) )
      return hb_astArrayNameType( szName );
   return szType;
}

/* The name promises a whole number: an `i` prefix (or a static's `si`). */
static HB_BOOL hb_astIsIntegerName( const char * szName )
{
   const char * szPrefix = szName ? hb_astInferFromPrefix( szName ) : NULL;
   return szPrefix && hb_stricmp( szPrefix, "INTEGER" ) == 0;
}

/* What an `i` name must not be given: a value that may hold a fraction,
   which the emitter's (long) cast would drop where Harbour keeps it — a
   division (Harbour's 5 / 2 is 2.5), a power, a literal with decimals,
   negated or in brackets. Pass 2.5's hard disqualifier is the same
   shape. Any other number is taken at its word: a call, a variable, a
   member say nothing either way. */
static HB_BOOL hb_astMayHoldFraction( PHB_EXPR pExpr )
{
   while( pExpr )
   {
      switch( pExpr->ExprType )
      {
         case HB_ET_NUMERIC:
            return pExpr->value.asNum.NumType != HB_ET_LONG;
         case HB_EO_DIV:
         case HB_EO_POWER:
            return HB_TRUE;
         case HB_EO_NEGATE:
            pExpr = pExpr->value.asOperator.pLeft;
            break;
         case HB_ET_LIST:   /* ( <expr> ) */
            if( ! pExpr->value.asList.pExprList ||
                pExpr->value.asList.pExprList->pNext )
               return HB_FALSE;
            pExpr = pExpr->value.asList.pExprList;
            break;
         default:
            return HB_FALSE;
      }
   }
   return HB_FALSE;
}

/*
 * Main type inference function.
 *
 * Returns a type string for use in AS <type> declarations.
 * Priority: initializer expression > Hungarian prefix > "USUAL"
 *
 * For NUMERIC from prefix + INTEGER/DECIMAL from initializer,
 * the initializer wins (more specific).
 */
const char * hb_astInferType( const char * szName, PHB_EXPR pInit )
{
   const char * szType;

   /* 1. Try to infer from initializer expression */
   szType = hb_astInferFromExpr( pInit );
   if( szType )
      return hb_astNameOverInit( szName, szType );

   /* 2. Try Hungarian notation prefix */
   szType = hb_astInferFromPrefix( szName );
   if( szType )
      return szType;

   /* 3. Fallback */
   return "USUAL";
}

/*
 * Infer type from a string INIT value (used for CLASS DATA).
 * Priority: INIT string analysis > Hungarian prefix > "USUAL"
 */
const char * hb_astInferTypeFromInit( const char * szName, const char * szInit )
{
   if( szInit && szInit[ 0 ] )
   {
      HB_SIZE n = strlen( szInit );

      /* .T. or .F. */
      if( ( n == 3 || n == 4 ) && szInit[ 0 ] == '.' &&
          szInit[ n - 1 ] == '.' )
         return "LOGICAL";

      /* Quoted string */
      if( ( szInit[ 0 ] == '"' && szInit[ n - 1 ] == '"' ) ||
          ( szInit[ 0 ] == '\'' && szInit[ n - 1 ] == '\'' ) )
         return "STRING";

      /* Empty array {} */
      if( szInit[ 0 ] == '{' && szInit[ n - 1 ] == '}' )
         return "ARRAY";

      /* NIL */
      if( hb_stricmp( szInit, "NIL" ) == 0 )
         return NULL;

      /* Numeric literal */
      if( ( szInit[ 0 ] >= '0' && szInit[ 0 ] <= '9' ) ||
          szInit[ 0 ] == '-' || szInit[ 0 ] == '+' )
      {
         HB_SIZE i;
         for( i = ( szInit[ 0 ] == '-' || szInit[ 0 ] == '+' ) ? 1 : 0; i < n; i++ )
         {
            if( szInit[ i ] != '.' && ( szInit[ i ] < '0' || szInit[ i ] > '9' ) )
               break;  /* not a simple number */
         }
         if( i == n )   /* `VAR iCount INIT 0` is long, as a local's is */
            return hb_astNameOverInit( szName, "NUMERIC" );
      }
   }

   /* Fall back to Hungarian prefix */
   return hb_astInferType( szName, NULL );
}

/* ================================================================
 * Type propagation — infer types from assignments
 * ================================================================ */

/* Simple type environment: array of name/type pairs */
#define HB_TYPEENV_MAX  1024

typedef struct
{
   const char * szName;
   const char * szType;
   HB_BOOL      fFrozen;   /* conflict-widened — refuse re-refinement */
   HB_BOOL      fDeclared; /* `AS CLASS X` / `AS ARRAY OF …`: the declaration's
                              type, which nothing changes (hb_typeEnvDeclare) */
   HB_BOOL      fMixed;    /* a record, FIXED array or typed list and another
                              value: frozen USUAL, `dynamic` in C# whatever
                              the name's prefix (hb_typeEnvFreezeMixed) */
   const char * szBlockSig; /* a variable holding a codeblock: the signature
                              of the one block it is given (BLOCK<P,…|R>,
                              hb_astBlockLiteralSig), "" for more than one
                              or a block of unknown shape, NULL for none */
} HB_TYPEENV_ENTRY;

typedef struct
{
   HB_TYPEENV_ENTRY entries[ HB_TYPEENV_MAX ];
   int          count;
   PHB_REFTAB   pRefTab;        /* active user-function table, or NULL */
   const char * szFile;         /* source file currently being walked (for warnings) */
   char         szSelfClass[ 128 ]; /* owning class when walking a method
                                       body (parsed from the func key
                                       `Class::Class__Method`), else "" */
   char         szFuncKey[ 256 ];   /* the reftab key of the routine being
                                       walked (W0043 reads its parameters),
                                       else "" */
   const char * szDeclRet;          /* the routine's declared return type
                                       (`FUNCTION f() AS INTEGER`), for the
                                       refine pass's audit, else NULL */
} HB_TYPEENV;

static void hb_typeEnvInit( HB_TYPEENV * pEnv, PHB_REFTAB pRefTab,
                            const char * szFile )
{
   pEnv->count   = 0;
   pEnv->pRefTab = pRefTab;
   pEnv->szFile  = szFile;
   pEnv->szSelfClass[ 0 ] = '\0';
   pEnv->szFuncKey[ 0 ] = '\0';
   pEnv->szDeclRet = NULL;
}

/* The current file's function list (the compiler's ast.pFuncList),
   published by the scan (hb_refTabCollect) and the emitter for the
   length of a file, as the reftab is (hb_astSetPrefixReftab): it is what
   tells a call to one of the file's STATIC functions from a call to a
   free function of the same name. */
static PHB_AST_NODE s_pFileFuncs = NULL;

/* The routine the refine walk (Pass 5) is in, for what a name in it is */
static PHB_AST_NODE s_pRefineFunc = NULL;

void hb_astSetFileFuncs( PHB_AST_NODE pFuncList )
{
   s_pFileFuncs = pFuncList;
}

HB_BOOL hb_astIsFileStaticFunc( const char * szName )
{
   PHB_AST_NODE pF;
   for( pF = s_pFileFuncs; pF; pF = pF->pNext )
      if( pF->type == HB_AST_FUNCTION && pF->value.asFunc.szName &&
          ( pF->value.asFunc.cScope & HB_FS_STATIC ) != 0 &&
          hb_stricmp( pF->value.asFunc.szName, szName ) == 0 )
         return HB_TRUE;
   return HB_FALSE;
}

/* A called function's return type from the reftab. A STATIC function is
   keyed `<FileBase>::<Name>` (hb_refTabCollect), so a call to one from
   its own file reads that row, as the emitter does: the bare name alone
   read nothing, and `oFirst := SharedIdsFixtureTable()` (ormtestsuite.prg)
   and `RETURN LangHashFromDB( … )` (languages.prg) stayed dynamic. The
   file's own function list decides it, not the key: member rows share the
   separator (`Class::member`), and a class may be named after its file
   (OrmTestSuite in ormtestsuite.prg, Queue in queue.prg). */
static const char * hb_typeEnvFuncRow( HB_TYPEENV * pEnv, const char * szFunc,
                                       char * szBuf, HB_SIZE nBuf )
{
   if( pEnv->szFile && ! strstr( szFunc, "::" ) &&
       hb_astIsFileStaticFunc( szFunc ) )
   {
      PHB_FNAME pSplit = hb_fsFNameSplit( pEnv->szFile );
      const char * szRow = NULL;
      if( pSplit && pSplit->szName )
      {
         hb_snprintf( szBuf, nBuf, "%s::%s", pSplit->szName, szFunc );
         szRow = szBuf;
      }
      if( pSplit )
         hb_xfree( pSplit );
      /* the file's own function: a free function of the same name
         elsewhere is not the one called */
      return szRow;
   }
   return szFunc;
}

/* The return type a called function's row holds: a generic function's
   ARRAY<T> as it stands, for a call to bind */
static const char * hb_typeEnvFuncRetDecl( HB_TYPEENV * pEnv, const char * szFunc )
{
   char szRow[ 256 ];
   const char * szKey;
   if( ! pEnv || ! pEnv->pRefTab || ! szFunc )
      return NULL;
   szKey = hb_typeEnvFuncRow( pEnv, szFunc, szRow, sizeof( szRow ) );
   return szKey ? hb_refTabReturnType( pEnv->pRefTab, szKey ) : NULL;
}

/* A generic function's ARRAY<T>, read without its call's arguments, is a
   plain ARRAY */
static const char * hb_typeEnvFuncReturnType( HB_TYPEENV * pEnv,
                                              const char * szFunc )
{
   const char * szRet = hb_typeEnvFuncRetDecl( pEnv, szFunc );
   if( hb_astIsTypeParam( szRet ) )
      return "USUAL";
   return hb_astTypeParamOf( szRet ) ? "ARRAY" : szRet;
}

static const char * hb_astInferExprType( PHB_EXPR pExpr, HB_TYPEENV * pEnv );
static HB_BOOL hb_astIsWholeCall( PHB_EXPR pExpr, HB_TYPEENV * pEnv );

/* A call's bindings of its callee's type parameters (szRow, the row it
   resolves to), aszBind[ HB_AST_TYPEPARAMS ] by letter: what the arguments
   passed for its ARRAY<T> parameters say, the first that says winning
   (hb_astTypeParamBindArg). A literal says nothing: the binding types it. */
static void hb_typeEnvCallBind( HB_TYPEENV * pEnv, const char * szRow,
                                PHB_EXPR pParms, const char ** aszBind )
{
   PHB_EXPR pArg;
   int iPos;

   memset( ( void * ) aszBind, 0, HB_AST_TYPEPARAMS * sizeof( const char * ) );
   if( ! pEnv || ! pEnv->pRefTab || ! szRow || ! pParms )
      return;
   if( pParms->ExprType == HB_ET_LIST || pParms->ExprType == HB_ET_ARGLIST ||
       pParms->ExprType == HB_ET_MACROARGLIST )
      pArg = pParms->value.asList.pExprList;
   else
      pArg = pParms;
   for( iPos = 0; pArg; pArg = pArg->pNext, iPos++ )
   {
      const HB_REFPARAM * pP = hb_refTabParam( pEnv->pRefTab, szRow, iPos );
      PHB_EXPR pEffective = pArg->ExprType == HB_ET_REFERENCE ?
                            pArg->value.asReference : pArg;
      if( pP && pP->fDeclType && hb_astTypeParamIn( pP->szType ) &&
          pEffective && pEffective->ExprType != HB_ET_NONE &&
          pEffective->ExprType != HB_ET_NIL &&
          pEffective->ExprType != HB_ET_ARRAY )
         hb_astTypeParamBindArg( pP->szType,
                                 hb_astIsTypeParam( pP->szType ) &&
                                 hb_astIsWholeLiteral( pEffective ) ? "INTEGER" :
                                 hb_astInferExprType( pEffective, pEnv ),
                                 aszBind );
   }
}

static HB_BOOL hb_typeEnvSet( HB_TYPEENV * pEnv, const char * szName,
                              const char * szType )
{
   int i;

   /* Update existing entry. A conflict-frozen slot refuses further
      refinement: two unrelated classes already widened it to USUAL,
      and letting the next fixed-point iteration lift it back to one
      arm's class re-triggers the widening — an USUAL <-> class
      oscillation that spins hb_astPropagate forever (adt2tbl/getrcptm/
      xzutil scan timeouts once ConstructORMTable made polymorphic
      class locals common). Returning FALSE leaves pfChanged alone. */
   for( i = 0; i < pEnv->count; i++ )
   {
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
      {
         if( pEnv->entries[ i ].fFrozen )
            return HB_FALSE;
         /* A write that stores the same type is not a change. Callers
            OR this into pfChanged and pass 2 loops while fChanged, so
            reporting a no-op write as a change spins on an env that
            has already stabilised. hb_typeEnvFreeze below already
            compares before reporting; this is the same guard here. */
         if( pEnv->entries[ i ].szType == szType )
            return HB_FALSE;
         if( pEnv->entries[ i ].szType && szType &&
             hb_stricmp( pEnv->entries[ i ].szType, szType ) == 0 )
            return HB_FALSE;
         pEnv->entries[ i ].szType = szType;
         return HB_TRUE;
      }
   }

   /* Add new entry */
   if( pEnv->count < HB_TYPEENV_MAX )
   {
      pEnv->entries[ pEnv->count ].szName = szName;
      pEnv->entries[ pEnv->count ].szType = szType;
      pEnv->entries[ pEnv->count ].fFrozen = HB_FALSE;
      pEnv->entries[ pEnv->count ].fDeclared = HB_FALSE;
      pEnv->entries[ pEnv->count ].fMixed = HB_FALSE;
      pEnv->entries[ pEnv->count ].szBlockSig = NULL;
      pEnv->count++;
      return HB_TRUE;
   }

   /* Env full. A silent drop would set callers' fChanged flag on every
      fixed-point iteration and spin forever (hb_astPropagate's pass 2
      loops while fChanged). Fail loud instead — if real-world code
      exceeds the limit, raise HB_TYPEENV_MAX rather than papering over
      a missing entry with broken type inference. */
   fprintf( stderr,
            "hbtranspiler: fatal: type environment full at %d entries "
            "(trying to add %s). Raise HB_TYPEENV_MAX in hbtypes.c.\n",
            HB_TYPEENV_MAX, szName );
   exit( 1 );
}

/* Set szName to szType and freeze the slot against re-refinement —
   used when class widening hits UNRELATED classes and must park the
   variable at USUAL permanently (a real ancestor stays unfrozen: a
   third sibling may widen it further up the chain, which is monotonic
   and terminates). */
static HB_BOOL hb_typeEnvFreeze( HB_TYPEENV * pEnv, const char * szName,
                                 const char * szType )
{
   int i;

   for( i = 0; i < pEnv->count; i++ )
   {
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
      {
         HB_BOOL fChanged;
         if( pEnv->entries[ i ].fDeclared )
            return HB_FALSE;   /* a declaration is not widened */
         fChanged = ! pEnv->entries[ i ].fFrozen ||
            hb_stricmp( pEnv->entries[ i ].szType, szType ) != 0;
         pEnv->entries[ i ].szType  = szType;
         pEnv->entries[ i ].fFrozen = HB_TRUE;
         return fChanged;
      }
   }
   if( hb_typeEnvSet( pEnv, szName, szType ) )
   {
      pEnv->entries[ pEnv->count - 1 ].fFrozen = HB_TRUE;
      return HB_TRUE;
   }
   return HB_FALSE;
}

/* szName held a record, a FIXED array or a typed list, each a C# type of
   its own, and then another value: frozen USUAL, and declared `dynamic`
   in C# (Pass 3) where an `a` name would otherwise keep its List<dynamic>,
   which takes neither */
static HB_BOOL hb_typeEnvFreezeMixed( HB_TYPEENV * pEnv, const char * szName )
{
   HB_BOOL fChanged = hb_typeEnvFreeze( pEnv, szName, "USUAL" );
   int     i;

   for( i = 0; i < pEnv->count; i++ )
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 &&
          ! pEnv->entries[ i ].fDeclared )
         pEnv->entries[ i ].fMixed = HB_TRUE;
   return fChanged;
}

static HB_BOOL hb_typeEnvMixed( HB_TYPEENV * pEnv, const char * szName )
{
   int i;

   for( i = 0; i < pEnv->count; i++ )
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
         return pEnv->entries[ i ].fMixed;
   return HB_FALSE;
}

/* szName is declared szType (`AS CLASS X`, `AS ARRAY OF …`): set and
   frozen, and not even hb_typeEnvFreeze moves it — unrelated classes
   assigned to it are W0041's business, not a reason to widen it. */
static void hb_typeEnvDeclare( HB_TYPEENV * pEnv, const char * szName,
                               const char * szType )
{
   int i;

   for( i = 0; i < pEnv->count; i++ )
   {
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
      {
         pEnv->entries[ i ].szType    = szType;
         pEnv->entries[ i ].fFrozen   = HB_TRUE;
         pEnv->entries[ i ].fDeclared = HB_TRUE;
         return;
      }
   }
   if( hb_typeEnvSet( pEnv, szName, szType ) )
   {
      pEnv->entries[ pEnv->count - 1 ].fFrozen   = HB_TRUE;
      pEnv->entries[ pEnv->count - 1 ].fDeclared = HB_TRUE;
   }
}

/* szName's entry, or NULL */
static HB_TYPEENV_ENTRY * hb_typeEnvEntry( HB_TYPEENV * pEnv, const char * szName )
{
   int i;

   for( i = 0; i < pEnv->count; i++ )
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
         return &pEnv->entries[ i ];
   return NULL;
}

/* HB_TRUE when szName carries a declared type */
static HB_BOOL hb_typeEnvIsDeclared( HB_TYPEENV * pEnv, const char * szName )
{
   int i;

   for( i = 0; i < pEnv->count; i++ )
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
         return pEnv->entries[ i ].fDeclared;
   return HB_FALSE;
}

/* True when szName's slot was frozen at USUAL: proved to hold values of
   no one type (RECOVER USING, unrelated classes). */
static HB_BOOL hb_typeEnvFrozenUsual( HB_TYPEENV * pEnv, const char * szName )
{
   int i;

   for( i = 0; i < pEnv->count; i++ )
   {
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
         return pEnv->entries[ i ].fFrozen && pEnv->entries[ i ].szType &&
                strcmp( pEnv->entries[ i ].szType, "USUAL" ) == 0;
   }
   return HB_FALSE;
}

static const char * hb_typeEnvGet( HB_TYPEENV * pEnv, const char * szName )
{
   int i;

   for( i = 0; i < pEnv->count; i++ )
   {
      if( hb_stricmp( pEnv->entries[ i ].szName, szName ) == 0 )
         return pEnv->entries[ i ].szType;
   }
   return NULL;
}

/* Line+key warning dedup shared by W0028-W0032 — defined with the ORM
   contract checks below. */
static HB_BOOL hb_astOrmSeen( int iLine, const char * szKey );

/* Concrete-class type test — defined with the propagation machinery
   below; needed early by the SEND member-type consult. */
static HB_BOOL hb_astIsClassType( const char * sz );

/* Lean, depth-capped resolver for the CLASS a receiver expression
   resolves to: variable receivers (Self / typeEnv class) and nested
   object-member chains (`a:b:c`) via the class-typed member registry
   (POSStatus::oClerk -> Clerk, name-seeded at scan). Deliberately NOT
   hb_astInferExprType — it does only reftab hash lookups, no
   constructor / ORM / operator inference, so calling it per SEND query
   stays cheap. The recursive FULL-inference form once blew scan from
   0.08s to 60s; the depth cap and lean body are what keep this safe. */
static HB_BOOL hb_astIsClassType( const char * sz );  /* fwd, defined below */
static const char * hb_astLeanArrayType( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                         int iDepth );  /* fwd, defined below */
static const char * hb_astSubscriptType( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                         int iDepth );  /* fwd, defined below */

static const char * hb_astResolveRecvClass( PHB_EXPR pRecv,
                                            HB_TYPEENV * pEnv, int iDepth )
{
   if( ! pRecv || iDepth > 3 || ! pEnv )
      return NULL;

   if( pRecv->ExprType == HB_ET_VARIABLE )
   {
      if( hb_stricmp( pRecv->value.asSymbol.name, "Self" ) == 0 )
         return pEnv->szSelfClass[ 0 ] ? pEnv->szSelfClass : NULL;
      {
         const char * szT = hb_typeEnvGet( pEnv,
            pRecv->value.asSymbol.name );
         return ( szT && hb_astIsClassType( szT ) ) ? szT : NULL;
      }
   }

   if( pRecv->ExprType == HB_ET_SEND &&
       pRecv->value.asMessage.szMessage && pEnv->pRefTab )
   {
      const char * szInner = hb_astResolveRecvClass(
         pRecv->value.asMessage.pObject, pEnv, iDepth + 1 );
      int iUp;
      for( iUp = 0; szInner && iUp < 16; iUp++ )
      {
         const char * szMT = hb_refTabReturnType( pEnv->pRefTab,
            hb_refTabMethodKey( szInner,
               pRecv->value.asMessage.szMessage ) );
         if( szMT && hb_astIsClassType( szMT ) )
            return szMT;   /* the member is class-typed -> that class */
         szInner = hb_refTabClassParent( pEnv->pRefTab, szInner );
      }
   }

   /* an element of a declared array (`aBuffer[ i ]:nType`, aBuffer AS
      ARRAY OF CLASS TranLine): its element class */
   if( pRecv->ExprType == HB_ET_ARRAYAT )
   {
      const char * szElem = hb_astArrayElemType(
         hb_astLeanArrayType( pRecv->value.asList.pExprList, pEnv, iDepth + 1 ) );
      return szElem && hb_astIsClassType( szElem ) ? szElem : NULL;
   }
   return NULL;
}

/* The type of an expression that holds an array, as cheaply as
   hb_astResolveRecvClass reads a receiver: a variable's env type, a
   member's reftab row (`::aBuffer`, `oTrans:aBuffer`, along the INHERIT
   chain), a call's return type. NULL when none of those says. */
static const char * hb_astLeanArrayType( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                         int iDepth )
{
   if( ! pExpr || iDepth > 3 || ! pEnv )
      return NULL;
   if( pExpr->ExprType == HB_ET_VARIABLE )
      return hb_typeEnvGet( pEnv, pExpr->value.asSymbol.name );
   if( pExpr->ExprType == HB_ET_SEND && pExpr->value.asMessage.szMessage )
   {
      PHB_EXPR pObj = pExpr->value.asMessage.pObject;
      const char * szCls = hb_astResolveRecvClass( pObj, pEnv, iDepth + 1 );
      int iUp;
      for( iUp = 0; pEnv->pRefTab && szCls && iUp < 16; iUp++ )
      {
         const char * szMT = hb_refTabReturnType( pEnv->pRefTab,
            hb_refTabMethodKey( szCls, pExpr->value.asMessage.szMessage ) );
         if( szMT )
            return szMT;
         szCls = hb_refTabClassParent( pEnv->pRefTab, szCls );
      }
      /* Self's members are in the env too, seeded from the class (Pass 0) */
      if( pObj && pObj->ExprType == HB_ET_VARIABLE &&
          hb_stricmp( pObj->value.asSymbol.name, "Self" ) == 0 )
         return hb_typeEnvGet( pEnv, pExpr->value.asMessage.szMessage );
      return NULL;
   }
   if( pExpr->ExprType == HB_ET_FUNCALL && pExpr->value.asFunCall.pFunName &&
       pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
      return hb_typeEnvFuncReturnType( pEnv,
                pExpr->value.asFunCall.pFunName->value.asSymbol.name );
   /* an element: `aDef[ 2 ][ 1 ]`, a record's field holding an array */
   if( pExpr->ExprType == HB_ET_ARRAYAT )
      return hb_astSubscriptType( pExpr, pEnv, iDepth + 1 );
   return NULL;
}

/* The type of `a[ i ]` (plan C12): a field of a record, when a is one and
   i a constant (a literal or a #define); else an element of a declared
   array (ARRAY<T>, FIXED<T>); else nothing. */
static const char * hb_astSubscriptType( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                         int iDepth )
{
   const char * szBase;
   if( ! pExpr || iDepth > 4 )
      return NULL;
   szBase = hb_astLeanArrayType( pExpr->value.asList.pExprList, pEnv, iDepth );
   if( szBase && pEnv && hb_astIsRecordType( pEnv->pRefTab, szBase ) )
   {
      long l = hb_astConstIndex( pExpr->value.asList.pIndex );
      return l > 0 ? hb_astRecordFieldType( pEnv->pRefTab, szBase, ( int ) l ) : NULL;
   }
   if( szBase && pEnv && hb_astIsShapeType( pEnv->pRefTab, szBase ) )
   {
      int iPos = hb_astShapeIndexPos( pEnv->pRefTab, szBase, pExpr->value.asList.pIndex );
      return iPos ? hb_astRecordFieldType( pEnv->pRefTab, szBase, iPos ) : NULL;
   }
   if( hb_astHashValueType( szBase ) )
      return hb_astHashValueType( szBase );   /* a typed hash's value, by any key */
   return hb_astArrayElemType( szBase );
}

/*
 * Infer the type of an expression using the type environment.
 * This extends hb_astInferFromExpr to handle variables and operators.
 */
/* NUMERIC or INTEGER: a number, decimal or whole */
static HB_BOOL hb_astIsNumberType( const char * szType )
{
   return szType && ( strcmp( szType, "NUMERIC" ) == 0 ||
                      strcmp( szType, "INTEGER" ) == 0 );
}

static const char * hb_astInferExprType( PHB_EXPR pExpr, HB_TYPEENV * pEnv )
{
   const char * szType;

   if( ! pExpr )
      return NULL;

   /* AClone() and hb_HClone() give back what they were given (HbRuntime's
      AClone<T>(T[]) and hb_HClone<K, V>): a FIXED array, a typed list, a
      record or a typed hash keeps its type (plan C16), where hbfuncs.tab's
      ARRAY failed a declared FIXED holder (W0041 at GetSQLiteInfo's
      aDbfFieldsInfo). Before the literal typer, which answers a HbRuntime
      builtin from the table; the argument's type needs the environment. */
   if( pExpr->ExprType == HB_ET_FUNCALL &&
       pExpr->value.asFunCall.pFunName &&
       pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
       pExpr->value.asFunCall.pFunName->value.asSymbol.name &&
       ( hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "ACLONE" ) == 0 ||
         hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "HB_HCLONE" ) == 0 ) )
   {
      PHB_EXPR pParms = pExpr->value.asFunCall.pParms;
      PHB_EXPR pFirst = pParms;
      if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                      pParms->ExprType == HB_ET_ARGLIST ) )
         pFirst = pParms->value.asList.pExprList;
      if( pFirst )
      {
         const char * szArg = hb_astInferExprType( pFirst, pEnv );
         if( szArg &&
             ( hb_astIsFixedType( szArg ) || hb_astArrayElemType( szArg ) ||
               hb_astIsRecordType( s_pPropRefTab, szArg ) ||
               ( hb_astIsHashFamily( szArg ) && hb_stricmp( szArg, "HASH" ) != 0 ) ) )
            return szArg;
      }
   }

   /* First try the simple literal-based inference */
   szType = hb_astInferFromExpr( pExpr );
   if( szType )
      return szType;

   switch( pExpr->ExprType )
   {
      case HB_ET_VARIABLE:
         /* Self is always OBJECT */
         if( hb_stricmp( pExpr->value.asSymbol.name, "Self" ) == 0 )
            return "OBJECT";
         /* Look up variable type in environment */
         {
            const char * szVarType = hb_typeEnvGet( pEnv, pExpr->value.asSymbol.name );
            if( szVarType )
               return szVarType;
            /* Fall back to Hungarian prefix for unknown variables (e.g. parameters) */
            return hb_astInferFromPrefix( pExpr->value.asSymbol.name );
         }

      case HB_ET_SEND:
         /* `f:exec( ... )`, f declared `AS FUNCTION Model`: what the
            model returns */
         if( pExpr->value.asMessage.szMessage && pEnv && pEnv->pRefTab &&
             hb_stricmp( pExpr->value.asMessage.szMessage, "exec" ) == 0 &&
             pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE )
         {
            const char * szF = hb_typeEnvGet( pEnv,
               pExpr->value.asMessage.pObject->value.asSymbol.name );
            if( szF && strncmp( szF, "FUNC<", 5 ) == 0 )
            {
               char szModel[ 160 ];
               HB_SIZE n = strlen( szF + 5 );
               if( n > 1 && n <= sizeof( szModel ) )
               {
                  memcpy( szModel, szF + 5, n - 1 );
                  szModel[ n - 1 ] = 0;
                  if( hb_refTabIsDefinedFunc( pEnv->pRefTab, szModel ) )
                     return hb_refTabReturnType( pEnv->pRefTab, szModel );
               }
               return NULL;
            }
         }
         /* Constructor pattern: ClassName():New() / ClassName():Init() →
            return the class name as the inferred type so subsequent
            uses of the resulting variable can be method-resolved
            against the right class. Only for a name the reftab knows
            as a class: `hbClass():New(...)` and `TOleAuto():New(...)`
            are RTL class functions whose New returns a runtime object
            — typing the local `hbClass` named a C# type that does not
            exist (CS0246, ormsql's ConstructTableInstance). Those fall
            through and end on the Hungarian prefix. With no reftab
            loaded there is nothing to check against and the old rule
            stands. */
         if( pExpr->value.asMessage.szMessage &&
             pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_FUNCALL )
         {
            PHB_EXPR pCall = pExpr->value.asMessage.pObject;
            const char * szMsg = pExpr->value.asMessage.szMessage;
            if( pCall->value.asFunCall.pFunName &&
                pCall->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
                ( hb_stricmp( szMsg, "NEW" ) == 0 ||
                  hb_stricmp( szMsg, "INIT" ) == 0 ) )
            {
               const char * szCls =
                  pCall->value.asFunCall.pFunName->value.asSymbol.name;
               if( ! pEnv || ! pEnv->pRefTab ||
                   hb_refTabIsClass( pEnv->pRefTab, szCls ) )
                  return szCls;
            }
         }

         /* ORM def-class receiver — `oDepartment:nNo` where the
            receiver's type is a mapped def class (seeded by the
            ConstructORMTable pattern below and carried through the
            normal class-type propagation). The def files fully type
            every field, so the accessor resolves to its exact type:
            oDepartment:nNo INTEGER but oPLU:nNo NUMERIC(long-backed) —
            per-class, never a global accessor merge. Map misses fall
            through: ORM base members (Seek/RecLock/lReadOnly...) keep
            their existing handling.

            The receiver is typed by a VARIABLE typeEnv lookup ONLY —
            deliberately not hb_astInferExprType. Recursing into the
            receiver subtree on every SEND type query re-infers shared
            subtrees per enclosing query, which goes super-linear on
            deep expressions: adt2tbl/getrcptm/xzutil blew a 60s scan
            timeout (baseline 0.08s) with the recursive form. Variable
            receivers are the whole ORM convention anyway. */
         if( pExpr->value.asMessage.szMessage &&
             pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE )
         {
            const char * szRecvType = hb_typeEnvGet( pEnv,
               pExpr->value.asMessage.pObject->value.asSymbol.name );
            if( szRecvType && hb_fieldTypesClassCanon( szRecvType ) )
            {
               const char * szCs = hb_fieldTypesMember(
                  szRecvType, pExpr->value.asMessage.szMessage, NULL );
               const char * szHb = hb_fieldTypesHbType( szCs );
               if( szHb )
                  return szHb;
            }
         }

         /* Declared class-member types — `Class::member` reftab rows
            registered from CLASS VAR ... AS <type> declarations at
            scan time. This is what makes a cross-file
            `oTransaction:nSaleClkNo` read as its declared AS INTEGER
            instead of the Hungarian prefix (the type env only seeds
            members of same-file classes). Walks the INHERIT chain so
            subclass receivers see ancestor members. */
         if( pExpr->value.asMessage.szMessage &&
             pExpr->value.asMessage.pObject &&
             pEnv && pEnv->pRefTab )
         {
            /* Resolve the receiver's class — variable OR nested chain
               (oPOSStatus:oClerk:...) — then look the member up along
               its INHERIT chain. */
            const char * szCls = hb_astResolveRecvClass(
               pExpr->value.asMessage.pObject, pEnv, 0 );
            int iDepth;
            for( iDepth = 0; szCls && iDepth < 16; iDepth++ )
            {
               char szMethodKey[ 256 ];
               const char * szMT = hb_refTabReturnType( pEnv->pRefTab,
                  hb_refTabMethodKey( szCls,
                     pExpr->value.asMessage.szMessage ) );
               if( szMT )
                  return szMT;
               /* A METHOD's row, `Class::Class__Method`, carries its return
                  type too, which the send passes on as a call passes on a
                  function's: `RETURN ::Label131()` and
                  `x := oObj:Method()` had read nothing (test132). */
               hb_snprintf( szMethodKey, sizeof( szMethodKey ), "%s::%s__%s",
                            szCls, szCls, pExpr->value.asMessage.szMessage );
               szMT = hb_refTabReturnType( pEnv->pRefTab, szMethodKey );
               if( szMT )
                  return szMT;
               szCls = hb_refTabClassParent( pEnv->pRefTab, szCls );
            }
         }

         /* SELF:member — check type environment first (for class DATA types),
            then fall back to Hungarian prefix */
         if( pExpr->value.asMessage.szMessage )
         {
            const char * szMemberType = hb_typeEnvGet( pEnv, pExpr->value.asMessage.szMessage );
            if( szMemberType )
               return szMemberType;
            return hb_astInferFromPrefix( pExpr->value.asMessage.szMessage );
         }
         return NULL;

      case HB_EO_PLUS:
      {
         /* Result type depends on operand types */
         const char * szLeft = hb_astInferExprType(
            pExpr->value.asOperator.pLeft, pEnv );
         const char * szRight = hb_astInferExprType(
            pExpr->value.asOperator.pRight, pEnv );

         if( ! szLeft || ! szRight )
            return NULL;

         /* STRING + STRING = STRING */
         if( strcmp( szLeft, "STRING" ) == 0 && strcmp( szRight, "STRING" ) == 0 )
            return "STRING";

         /* INTEGER + INTEGER = INTEGER; any other two numbers NUMERIC
            (one family, as in the reftab: `Len( c ) + 1` is a number) */
         if( hb_astIsNumberType( szLeft ) && hb_astIsNumberType( szRight ) )
            return strcmp( szLeft, "INTEGER" ) == 0 &&
                   strcmp( szRight, "INTEGER" ) == 0 ? "INTEGER" : "NUMERIC";

         /* DATE + a number = DATE */
         if( strcmp( szLeft, "DATE" ) == 0 && hb_astIsNumberType( szRight ) )
            return "DATE";

         return NULL;
      }

      case HB_EO_MULT:
      case HB_EO_MOD:
      {
         /* INTEGER * INTEGER and INTEGER % INTEGER are whole, as the sum
            is and as C# has them (long op long is long) */
         const char * szLeft = hb_astInferExprType(
            pExpr->value.asOperator.pLeft, pEnv );
         const char * szRight = hb_astInferExprType(
            pExpr->value.asOperator.pRight, pEnv );
         if( szLeft && szRight && strcmp( szLeft, "INTEGER" ) == 0 &&
             strcmp( szRight, "INTEGER" ) == 0 )
            return "INTEGER";
         return "NUMERIC";
      }

      case HB_EO_DIV:
      case HB_EO_POWER:
         /* Arithmetic-only in Harbour, as `*` and `%` are: there is no
            other meaning, so the result is a number even when an operand's
            type has not been inferred yet. This is what lets `n / 2` infer
            NUMERIC for an untyped parameter `n`. A quotient and a power are
            never taken for whole. */
         return "NUMERIC";

      case HB_EO_MINUS:
      {
         /* MINUS is polymorphic between NUMERIC and DATE-DATE. If we
            don't know either operand, we still know the result is one
            of those — but for type-mapping purposes that's not useful.
            Default to NUMERIC since DATE-DATE is rare in practice. */
         const char * szLeft = hb_astInferExprType(
            pExpr->value.asOperator.pLeft, pEnv );
         const char * szRight = hb_astInferExprType(
            pExpr->value.asOperator.pRight, pEnv );

         if( szLeft && szRight &&
             strcmp( szLeft, "DATE" ) == 0 && strcmp( szRight, "DATE" ) == 0 )
            return "NUMERIC";  /* DATE - DATE = days */
         if( szLeft && szRight &&
             strcmp( szLeft, "INTEGER" ) == 0 && strcmp( szRight, "INTEGER" ) == 0 )
            return "INTEGER";  /* as the sum is */
         if( szLeft && szRight &&
             strcmp( szLeft, "DATE" ) == 0 && hb_astIsNumberType( szRight ) )
            return "DATE";     /* DATE - days = a date, as DATE + days is */

         /* All other minus uses (NUMERIC - NUMERIC, NUMERIC - unknown,
            unknown - unknown) → NUMERIC. */
         return "NUMERIC";
      }

      case HB_EO_EQUAL:
      case HB_EO_EQ:
      case HB_EO_NE:
      case HB_EO_LT:
      case HB_EO_GT:
      case HB_EO_LE:
      case HB_EO_GE:
      case HB_EO_AND:
      case HB_EO_OR:
      case HB_EO_NOT:
         return "LOGICAL";

      case HB_EO_NEGATE:
      {
         const char * szOp = hb_astInferExprType(
            pExpr->value.asOperator.pLeft, pEnv );
         return szOp;
      }

      case HB_EO_PREINC:
      case HB_EO_PREDEC:
      case HB_EO_POSTINC:
      case HB_EO_POSTDEC:
      {
         const char * szOp = hb_astInferExprType(
            pExpr->value.asOperator.pLeft, pEnv );
         return szOp;
      }

      case HB_EO_PLUSEQ:
      case HB_EO_MINUSEQ:
      case HB_EO_MULTEQ:
      case HB_EO_DIVEQ:
      case HB_EO_MODEQ:
      case HB_EO_EXPEQ:
         /* Compound assignment — type of variable */
         return hb_astInferExprType( pExpr->value.asOperator.pLeft, pEnv );

      case HB_ET_IIF:
      {
         /* IIF( cond, a, b ) is the type its two branches share, as C#'s
            `cond ? a : b` is: settflag's and buffflag's 100 setters are
            `RETURN IIF( lx, hb_bitOr(...), hb_bitAnd(...) )` and returned
            dynamic. The branches merge as disagreeing RETURNs do
            (hb_astCollectReturnTypes) but for classes: INTEGER beside
            NUMERIC is NUMERIC (C# widens long to decimal), the HASH family
            merges; anything else unequal, NIL included, says nothing. */
         PHB_EXPR pCond = pExpr->value.asList.pExprList;
         PHB_EXPR pTrue = pCond ? pCond->pNext : NULL;
         PHB_EXPR pFalse = pTrue ? pTrue->pNext : NULL;
         const char * szTrue, * szFalse, * szHash;

         if( ! pFalse )
            return NULL;
         szTrue = hb_astInferExprType( pTrue, pEnv );
         if( ! szTrue )
            return NULL;
         szFalse = hb_astInferExprType( pFalse, pEnv );
         if( ! szFalse )
            return NULL;
         if( strcmp( szTrue, szFalse ) == 0 )
            return szTrue;
         if( hb_astIsArrayType( szTrue ) && hb_astIsArrayType( szFalse ) )
            return "ARRAY";   /* element types that differ say nothing */
         if( ( strcmp( szTrue, "INTEGER" ) == 0 || strcmp( szTrue, "NUMERIC" ) == 0 ) &&
             ( strcmp( szFalse, "INTEGER" ) == 0 || strcmp( szFalse, "NUMERIC" ) == 0 ) )
            return "NUMERIC";
         if( ( szHash = hb_astHashFamilyMerge( szTrue, szFalse ) ) != NULL )
            return szHash;
         return NULL;
      }

      case HB_ET_ARRAYAT:
         /* an element of a declared array (ARRAY<T>, FIXED<T>) is a T, a
            record's field by a constant subscript is the field's type; of
            any other array, or of a hash, nothing is known. The array is
            read as cheaply as a receiver is (hb_astLeanArrayType): EasiPOS
            has some 7,000 element reads, and full inference of each one's
            operand slowed the scan. */
         return hb_astSubscriptType( pExpr, pEnv, 0 );

      case HB_ET_FUNCALL:
         /* Infer return types for known functions:
              1. stdlib   — hbfuncs.tab knowledge file
              2. user     — hbreftab.tab (cross-file pre-scan output) */
         if( pExpr->value.asFunCall.pFunName &&
             pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
         {
            const char * szFunc =
               pExpr->value.asFunCall.pFunName->value.asSymbol.name;
            const char * szRet;

            /* ORM construction — ConstructORMTable(XxxDef(...), ...)
               names the def factory lexically in its first argument;
               when the fieldtypes map knows the model it builds, the
               expression IS an instance of that generated class (emitted
               as `new XxxTable(...)`), so return the model's name.
               Checked before the generic return-type tables: reftab
               knows ConstructORMTable only as OBJECT-returning. The
               3 corpus sites that pass a variable/hash instead of a
               XxxDef() call miss here and stay dynamic. */
            if( hb_stricmp( szFunc, "ConstructORMTable" ) == 0 )
            {
               PHB_EXPR pParms = pExpr->value.asFunCall.pParms;
               PHB_EXPR pFirst = pParms;
               if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                               pParms->ExprType == HB_ET_ARGLIST ) )
                  pFirst = pParms->value.asList.pExprList;
               if( pFirst && pFirst->ExprType == HB_ET_FUNCALL &&
                   pFirst->value.asFunCall.pFunName &&
                   pFirst->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
               {
                  /* the model the factory builds (PLUDef -> PLUTable) */
                  const char * szCanon = hb_fieldTypesModelOf(
                     pFirst->value.asFunCall.pFunName->value.asSymbol.name );
                  if( szCanon )
                     return szCanon;
               }
            }

            /* Min(), Max(), Abs() and Mod() of whole numbers are whole */
            if( hb_astIsWholeCall( pExpr, pEnv ) )
               return "INTEGER";

            /* a name the program defines is the program's: hbfuncs.tab
               types hbnf's FT_Elapsed(), not EasiPOS's own (test172) */
            szRet = hb_refTabIsDefinedFunc( s_pPropRefTab, szFunc ) ? NULL :
                    hb_funcTabReturnType( szFunc );
            if( szRet )
               return szRet;
            szRet = hb_typeEnvFuncRetDecl( pEnv, szFunc );
            /* a generic function's ARRAY<T>, or its T: what this call
               binds T to */
            if( hb_astTypeParamIn( szRet ) )
            {
               const char * aszBind[ HB_AST_TYPEPARAMS ];
               char szRow[ 256 ];
               hb_typeEnvCallBind( pEnv, hb_typeEnvFuncRow( pEnv, szFunc, szRow, sizeof( szRow ) ),
                                   pExpr->value.asFunCall.pParms, aszBind );
               return hb_astTypeParamSubst( szRet, aszBind );
            }
            return szRet;
         }
         return NULL;

      default:
         break;
   }

   return NULL;
}

/* A concrete class name — anything that is not one of the built-in
   scalar / marker type tags (mirrors hbreftab's hb_refTabIsScalarType,
   which is file-static there). Used to decide when two differing
   assignment types are both classes and should widen to a common
   ancestor rather than conflict. OBJECT/USUAL are markers, not classes. */
static HB_BOOL hb_astIsClassType( const char * sz )
{
   if( ! sz || ! *sz )
      return HB_FALSE;
   return
      hb_stricmp( sz, "NUMERIC"   ) != 0 && hb_stricmp( sz, "INTEGER"   ) != 0 &&
      hb_stricmp( sz, "DECIMAL"   ) != 0 && hb_stricmp( sz, "STRING"    ) != 0 &&
      hb_stricmp( sz, "CHARACTER" ) != 0 && hb_stricmp( sz, "LOGICAL"   ) != 0 &&
      hb_stricmp( sz, "DATE"      ) != 0 && hb_stricmp( sz, "TIMESTAMP" ) != 0 &&
      hb_stricmp( sz, "ARRAY"     ) != 0 && ! hb_astIsHashFamily( sz ) &&
      hb_stricmp( sz, "BLOCK"     ) != 0 && hb_stricmp( sz, "CODEBLOCK" ) != 0 &&
      strncmp( sz, "BLOCK<", 6 ) != 0 &&  /* a block parameter with its signature */
      hb_stricmp( sz, "NIL"       ) != 0 && hb_stricmp( sz, "SYMBOL"    ) != 0 &&
      hb_stricmp( sz, "POINTER"   ) != 0 && hb_stricmp( sz, "OBJECT"    ) != 0 &&
      hb_stricmp( sz, "USUAL"     ) != 0 && hb_stricmp( sz, "FUNREF"    ) != 0 &&
      strncmp( sz, "FUNC<", 5 ) != 0 &&   /* a declared function pointer */
      ! hb_astIsArrayType( sz );     /* ARRAY<T>: an array, not a class */
}

/* W0041: may a value of type szActual go where szDecl was declared?
   Unknown values (no type, USUAL, OBJECT, NIL) may: C# converts them at
   run time, as it does today. A class is accepted by itself and its
   ancestors; two classes the reftab cannot relate (an ORM model, whose
   parents are in the fieldtypes map) are let through rather than guessed
   at. An ARRAY<T> takes any plain array and an ARRAY<U> of a T. */
static HB_BOOL hb_astDeclAccepts( const char * szDecl, const char * szActual )
{
   const char * szDeclElem;

   if( ! szDecl || ! szActual || hb_stricmp( szActual, "USUAL" ) == 0 ||
       hb_stricmp( szActual, "OBJECT" ) == 0 || hb_stricmp( szActual, "NIL" ) == 0 ||
       hb_stricmp( szDecl, szActual ) == 0 )
      return HB_TRUE;
   /* a declared function pointer (`AS FUNCTION Name`, FUNC<Name>) takes
      a function reference (`@Other()`, which the inference calls a BLOCK,
      as it does an `f` name) or another such pointer; whether the
      function has the signature is the C# compiler's to say, at the
      reference */
   if( strncmp( szDecl, "FUNC<", 5 ) == 0 )
      return hb_stricmp( szActual, "FUNREF" ) == 0 || hb_stricmp( szActual, "BLOCK" ) == 0 ||
             strncmp( szActual, "BLOCK<", 6 ) == 0 || strncmp( szActual, "FUNC<", 5 ) == 0;
   /* a FIXED array is a C# array, a typed list a List<string>, any other
      array a List<dynamic>: none takes another (a literal is checked
      element by element before this) */
   if( ( hb_astIsFixedType( szDecl ) != hb_astIsFixedType( szActual ) ||
         hb_astIsTypedList( szDecl ) != hb_astIsTypedList( szActual ) ) &&
       ( hb_astIsArrayType( szDecl ) || hb_astIsArrayType( szActual ) ) )
      return HB_FALSE;
   if( ( szDeclElem = hb_astArrayElemType( szDecl ) ) != NULL )
   {
      const char * szActElem = hb_astArrayElemType( szActual );
      if( ! hb_astIsArrayType( szActual ) )
         return HB_FALSE;
      return ! szActElem || hb_astDeclAccepts( szDeclElem, szActElem );
   }
   if( strcmp( szDecl, "HbShape" ) == 0 )
      return hb_astIsShapeType( s_pPropRefTab, szActual );
   if( hb_astIsClassType( szDecl ) )
   {
      if( ! hb_astIsClassType( szActual ) )
         return HB_FALSE;
      if( ! s_pPropRefTab || ! hb_refTabIsClass( s_pPropRefTab, szDecl ) ||
          ! hb_refTabIsClass( s_pPropRefTab, szActual ) )
         return HB_TRUE;
      return hb_refTabIsKindOf( s_pPropRefTab, szActual, szDecl );
   }
   /* a declared scalar (a function's or an element's): the numbers agree,
      and an array type is an array */
   if( ( hb_stricmp( szDecl, "NUMERIC" ) == 0 || hb_stricmp( szDecl, "INTEGER" ) == 0 ) &&
       ( hb_stricmp( szActual, "NUMERIC" ) == 0 || hb_stricmp( szActual, "INTEGER" ) == 0 ) )
      return HB_TRUE;
   if( hb_stricmp( szDecl, "ARRAY" ) == 0 && hb_astIsArrayType( szActual ) )
      return HB_TRUE;
   /* typed values (HASHC<T>) are their own C# type: only the same type
      goes in (equal strings were accepted above; a literal is checked
      value by value before this); a weak HASH, or one keyed the same,
      goes into a declared hash with dynamic values */
   if( hb_astHashValueType( szDecl ) || hb_astHashValueType( szActual ) )
      return HB_FALSE;
   if( hb_astHashFamilyMerge( szDecl, szActual ) )
      return HB_TRUE;
   return HB_FALSE;
}

/* A downcast (plan C11): szFrom, a class, is a proper ancestor of szTo,
   the class a name or a declaration gives the slot it goes into
   (`oItemTranLine := oLine`, oLine a TranLine). The name or the
   declaration is the claim, as a cast is in C#, which the emitter writes
   (hb_csDowncastTo); a wrong one throws there, at the claim, where Harbour
   goes on until the first message the object does not answer. Two
   classes neither of which inherits from the other are not one. */
static HB_BOOL hb_astIsDowncast( const char * szTo, const char * szFrom )
{
   return szTo && szFrom && s_pPropRefTab &&
          hb_astIsClassType( szTo ) && hb_astIsClassType( szFrom ) &&
          hb_stricmp( szTo, szFrom ) != 0 &&
          hb_refTabIsKindOf( s_pPropRefTab, szTo, szFrom );
}

/* W0040 / W0041, once per file, line and name (hb_astOrmSeen, whose
   table hb_astWarnScope clears per file) */
static void hb_astDeclWarn( const char * szCode, const char * szFile, int iLine,
                            const char * szName, const char * szMsg )
{
   char szKey[ 192 ];
   const char * szBase = szFile ? szFile : "?";
   const char * p;
   for( p = szBase; *p; p++ )
      if( *p == '/' || *p == '\\' )
         szBase = p + 1;
   hb_snprintf( szKey, sizeof( szKey ), "%s %s %s", szCode, szBase, szName ? szName : "?" );
   if( hb_astOrmSeen( iLine, szKey ) )
      return;
   fprintf( stderr, "hbtranspiler: %s(%d): warning %s  %s\n",
            hb_strCollapsePath( szFile ? szFile : "?" ), iLine, szCode, szMsg );
}

/* W0041 for a value of type szActual going into something declared
   szDecl, at iLine. szWhat says what, with a %s where the value's type
   goes: "assigning %s to 'oX'", "passing %s as 'oX' to 'F'". */
static void hb_astDeclCheck( const char * szDecl, const char * szActual,
                             const char * szFile, int iLine,
                             const char * szName, const char * szWhat )
{
   char szDone[ 256 ];
   char szMsg[ 320 ];
   /* a subclass, or a parent going into a declared subclass (a downcast:
      the declaration claims it, and C# casts) */
   if( hb_astDeclAccepts( szDecl, szActual ) ||
       hb_astIsDowncast( szDecl, szActual ) )
      return;
   hb_snprintf( szDone, sizeof( szDone ), szWhat, szActual );
   hb_snprintf( szMsg, sizeof( szMsg ), "%s, declared %s", szDone, szDecl );
   hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
}

/* W0041 for the value of pExpr going into something declared szDecl: a
   `{ … }` literal for a record is checked by count and field by field,
   one for an array (FIXED<T>, ARRAY<T>) element by element, each under
   its own declared type (plan C12); any other value by its type
   (hb_astDeclCheck). */
static HB_BOOL hb_astNumericConstant( PHB_EXPR pExpr );
static HB_BOOL hb_astConstantHasFraction( PHB_EXPR pExpr );
static HB_BOOL hb_astIsWholeValue( PHB_EXPR pExpr, HB_TYPEENV * pEnv );

/* Min(), Max(), Abs() and Mod(): HbRuntime has each for decimals and for
   longs, and C# binds the long one when every argument is a long, so the
   call's type follows its arguments, as an operator's does. Not for a
   function of the name the program defines. */
HB_BOOL hb_astWholeInWholeOut( const char * szName )
{
   return szName && ( hb_stricmp( szName, "MIN" ) == 0 || hb_stricmp( szName, "MAX" ) == 0 ||
                      hb_stricmp( szName, "ABS" ) == 0 || hb_stricmp( szName, "MOD" ) == 0 ) &&
          ! hb_refTabIsDefinedFunc( s_pPropRefTab, szName );
}

/* Such a call with whole numbers for all its arguments */
static HB_BOOL hb_astIsWholeCall( PHB_EXPR pExpr, HB_TYPEENV * pEnv )
{
   PHB_EXPR pArg;
   int n = 0;

   if( ! pExpr || pExpr->ExprType != HB_ET_FUNCALL || ! pExpr->value.asFunCall.pFunName ||
       pExpr->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME ||
       ! hb_astWholeInWholeOut( pExpr->value.asFunCall.pFunName->value.asSymbol.name ) )
      return HB_FALSE;
   pArg = pExpr->value.asFunCall.pParms;
   if( pArg && ( pArg->ExprType == HB_ET_LIST || pArg->ExprType == HB_ET_ARGLIST ) )
      pArg = pArg->value.asList.pExprList;
   for( ; pArg; pArg = pArg->pNext, n++ )
      if( pArg->ExprType == HB_ET_NONE || ! hb_astIsWholeValue( pArg, pEnv ) )
         return HB_FALSE;
   return n > 0;
}

/* A value that is a whole number in C# too, a long: a literal with no
   fraction, something the scan types INTEGER, or a sum, difference,
   product or remainder of two such (`iIndex + 1`), which the inference
   calls NUMERIC for the literal's sake */
static HB_BOOL hb_astIsWholeValue( PHB_EXPR pExpr, HB_TYPEENV * pEnv )
{
   const char * szT;

   while( pExpr && ( pExpr->ExprType == HB_ET_LIST || pExpr->ExprType == HB_ET_ARGLIST ) &&
          pExpr->value.asList.pExprList && ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   if( ! pExpr )
      return HB_FALSE;
   if( hb_astNumericConstant( pExpr ) )
      return ! hb_astConstantHasFraction( pExpr );
   if( pExpr->ExprType == HB_EO_PLUS || pExpr->ExprType == HB_EO_MINUS ||
       pExpr->ExprType == HB_EO_MULT || pExpr->ExprType == HB_EO_MOD )
      return hb_astIsWholeValue( pExpr->value.asOperator.pLeft, pEnv ) &&
             hb_astIsWholeValue( pExpr->value.asOperator.pRight, pEnv );
   if( hb_astIsWholeCall( pExpr, pEnv ) )
      return HB_TRUE;
   /* IIF( l, a, b ): as whole as its two branches, as C# types it */
   if( pExpr->ExprType == HB_ET_IIF && pExpr->value.asList.pExprList &&
       pExpr->value.asList.pExprList->pNext &&
       pExpr->value.asList.pExprList->pNext->pNext )
      return hb_astIsWholeValue( pExpr->value.asList.pExprList->pNext, pEnv ) &&
             hb_astIsWholeValue( pExpr->value.asList.pExprList->pNext->pNext, pEnv );
   szT = hb_astInferExprType( pExpr, pEnv );
   return szT && hb_stricmp( szT, "INTEGER" ) == 0;
}

/* Round( x, n ) with n a literal of 0 or less: a whole number by value,
   though a decimal in C# (HbRuntime.Round), so the (long) the emitter
   writes for it loses nothing. Not the program's own function of the
   name. */
static HB_BOOL hb_astIsRoundToWhole( PHB_EXPR pExpr )
{
   PHB_EXPR pArg;
   PHB_EXPR pDec;

   if( ! pExpr || pExpr->ExprType != HB_ET_FUNCALL || ! pExpr->value.asFunCall.pFunName ||
       pExpr->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME ||
       hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "ROUND" ) != 0 ||
       hb_refTabIsDefinedFunc( s_pPropRefTab, "ROUND" ) )
      return HB_FALSE;
   pArg = pExpr->value.asFunCall.pParms;
   if( pArg && ( pArg->ExprType == HB_ET_LIST || pArg->ExprType == HB_ET_ARGLIST ) )
      pArg = pArg->value.asList.pExprList;
   if( ! pArg || pArg->ExprType == HB_ET_NONE || ! pArg->pNext || pArg->pNext->pNext )
      return HB_FALSE;
   pDec = pArg->pNext;
   if( ! hb_astNumericConstant( pDec ) || hb_astConstantHasFraction( pDec ) )
      return HB_FALSE;
   if( pDec->ExprType == HB_EO_NEGATE )
      return HB_TRUE;
   return pDec->value.asNum.NumType == HB_ET_LONG ? pDec->value.asNum.val.l <= 0
                                                  : pDec->value.asNum.val.d <= 0;
}

/* What a whole-number name or parameter may be given without losing a
   fraction to C#'s (long): a whole value (hb_astIsWholeValue), a Round()
   to no decimals, or a sum, difference, product or remainder of such.
   The NARROW audits' test; a value C# itself must hold as a long (a
   typed list's element) is hb_astIsWholeValue()'s. */
static HB_BOOL hb_astIsWholeByValue( PHB_EXPR pExpr, HB_TYPEENV * pEnv )
{
   while( pExpr && ( pExpr->ExprType == HB_ET_LIST || pExpr->ExprType == HB_ET_ARGLIST ) &&
          pExpr->value.asList.pExprList && ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   if( ! pExpr )
      return HB_FALSE;
   if( hb_astIsRoundToWhole( pExpr ) )
      return HB_TRUE;
   if( pExpr->ExprType == HB_EO_PLUS || pExpr->ExprType == HB_EO_MINUS ||
       pExpr->ExprType == HB_EO_MULT || pExpr->ExprType == HB_EO_MOD )
      return hb_astIsWholeByValue( pExpr->value.asOperator.pLeft, pEnv ) &&
             hb_astIsWholeByValue( pExpr->value.asOperator.pRight, pEnv );
   if( pExpr->ExprType == HB_EO_NEGATE )
      return hb_astIsWholeByValue( pExpr->value.asOperator.pLeft, pEnv );
   /* an `i` or `si` name is a long in C# whatever was last given it (the
      scan's type of `siDecs := 1` is NUMERIC, the literal's), unless it
      is declared otherwise */
   if( pExpr->ExprType == HB_ET_VARIABLE && hb_astIsIntegerName( pExpr->value.asSymbol.name ) &&
       ( ! hb_typeEnvIsDeclared( pEnv, pExpr->value.asSymbol.name ) ||
         hb_stricmp( hb_typeEnvGet( pEnv, pExpr->value.asSymbol.name ), "INTEGER" ) == 0 ) )
      return HB_TRUE;
   return hb_astIsWholeValue( pExpr, pEnv );
}

static void hb_astDeclCheckExpr( const char * szDecl, PHB_EXPR pExpr,
                                 HB_TYPEENV * pEnv, const char * szFile, int iLine,
                                 const char * szName, const char * szWhat )
{
   PHB_EXPR pItem;

   if( ! szDecl || ! pExpr )
      return;
   while( ( pExpr->ExprType == HB_ET_LIST || pExpr->ExprType == HB_ET_ARGLIST ) &&
          pExpr->value.asList.pExprList && ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   /* `Array( n )` for a typed list is emitted as that list */
   if( hb_astIsArrayOfCall( pExpr, szDecl ) )
      return;
   if( pExpr->ExprType == HB_ET_ARRAY && pEnv &&
       hb_astIsRecordType( pEnv->pRefTab, szDecl ) )
   {
      int nFields = hb_astRecordFieldCount( pEnv->pRefTab, szDecl );
      int n = 0, i = 1;
      for( pItem = pExpr->value.asList.pExprList; pItem; pItem = pItem->pNext )
         n++;
      if( n != nFields )
      {
         char szVal[ 64 ], szDone[ 256 ], szMsg[ 320 ];
         hb_snprintf( szVal, sizeof( szVal ), "an array of %d elements", n );
         hb_snprintf( szDone, sizeof( szDone ), szWhat, szVal );
         hb_snprintf( szMsg, sizeof( szMsg ), "%s, declared %s, a record of %d fields",
                      szDone, szDecl, nFields );
         hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
         return;
      }
      for( pItem = pExpr->value.asList.pExprList; pItem; pItem = pItem->pNext, i++ )
      {
         const char * szField = hb_astRecordFieldName( pEnv->pRefTab, szDecl, i );
         const char * szType = hb_astRecordFieldType( pEnv->pRefTab, szDecl, i );
         char szInto[ 192 ];
         if( ! szType )
            continue;
         /* a whole-number field takes no decimal, as a List<long> takes
            none: the record's constructor wants a long, and C# refuses
            the decimal where the scan said nothing */
         if( hb_stricmp( szType, "INTEGER" ) == 0 && ! hb_astIsWholeValue( pItem, pEnv ) )
         {
            const char * szT = hb_astInferExprType( pItem, pEnv );
            if( szT && hb_stricmp( szT, "NUMERIC" ) == 0 )
            {
               char szMsg[ 256 ];
               hb_snprintf( szMsg, sizeof( szMsg ),
                            "putting NUMERIC, a decimal, into '%s' of '%s', a whole number",
                            szField ? szField : "?", szDecl );
               hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
               continue;
            }
         }
         hb_snprintf( szInto, sizeof( szInto ), "putting %%s into '%s' of '%s'",
                      szField ? szField : "?", szDecl );
         hb_astDeclCheckExpr( szType, pItem, pEnv, szFile, iLine, szName, szInto );
      }
      return;
   }
   if( pExpr->ExprType == HB_ET_ARRAY && hb_astArrayElemType( szDecl ) )
   {
      const char * szElem = hb_astArrayElemType( szDecl );
      char szInto[ 192 ];
      hb_snprintf( szInto, sizeof( szInto ), "putting %%s into '%s'",
                   szName ? szName : "an array" );
      for( pItem = pExpr->value.asList.pExprList; pItem; pItem = pItem->pNext )
      {
         /* a List<long> takes no decimal, as AAdd() into one does not
            (hb_astCheckElemWrite): `new List<long> { nValue }` is no C# */
         if( hb_astIsWholeList( szDecl ) && ! hb_astIsWholeValue( pItem, pEnv ) )
         {
            const char * szT = hb_astInferExprType( pItem, pEnv );
            if( szT && hb_stricmp( szT, "NUMERIC" ) == 0 )
            {
               char szMsg[ 256 ];
               hb_snprintf( szMsg, sizeof( szMsg ),
                            "putting NUMERIC, a decimal, into '%s', a List<long>",
                            szName ? szName : "an array" );
               hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
               continue;
            }
         }
         hb_astDeclCheckExpr( szElem, pItem, pEnv, szFile, iLine, szName, szInto );
      }
      return;
   }
   if( pExpr->ExprType == HB_ET_HASH && pEnv && hb_astIsShapeType( pEnv->pRefTab, szDecl ) )
   {
      /* `{ "Key" => v, … }` for a shape: every key one the shape declares,
         a string literal, its value under the key's type, and every key
         of the shape there, since Harbour's hash has the keys the literal
         names and the C# class has them all. `{ => }` is the shape with
         nothing set yet, built key by key after. */
      HB_BOOL afSeen[ 160 ];
      int nKeys = hb_astRecordFieldCount( pEnv->pRefTab, szDecl );
      int i, nMissing = 0;
      const char * szFirst = NULL;
      char szMsg[ 320 ];
      memset( afSeen, 0, sizeof( afSeen ) );
      if( ! pExpr->value.asList.pExprList )
         return;
      for( pItem = pExpr->value.asList.pExprList; pItem && pItem->pNext;
           pItem = pItem->pNext->pNext )
      {
         PHB_EXPR pKey = pItem;
         int iPos = hb_astShapeIndexPos( pEnv->pRefTab, szDecl, pKey );
         const char * szType;
         char szInto[ 192 ];
         if( ! iPos )
         {
            if( pKey->ExprType == HB_ET_STRING )
               hb_snprintf( szMsg, sizeof( szMsg ), "a literal with the key \"%s\", which SHAPE %s has not",
                            pKey->value.asString.string, szDecl );
            else
               hb_snprintf( szMsg, sizeof( szMsg ),
                            "a literal with a key that is not a string constant, for SHAPE %s", szDecl );
            hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
            continue;
         }
         if( iPos <= 160 )
            afSeen[ iPos - 1 ] = HB_TRUE;
         /* an optional key with no value is one the literal leaves out:
            Harbour would send the NIL, and C# has nothing to send */
         if( pItem->pNext->ExprType == HB_ET_NIL &&
             hb_astShapeKeyOptional( pEnv->pRefTab, szDecl, iPos ) )
         {
            hb_snprintf( szMsg, sizeof( szMsg ),
                         "NIL for \"%s\", an OPTIONAL key of SHAPE %s: a key with no value is left out",
                         pKey->value.asString.string, szDecl );
            hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
            continue;
         }
         szType = hb_astRecordFieldType( pEnv->pRefTab, szDecl, iPos );
         if( ! szType )
            continue;
         if( hb_stricmp( szType, "INTEGER" ) == 0 && ! hb_astIsWholeValue( pItem->pNext, pEnv ) )
         {
            const char * szT = hb_astInferExprType( pItem->pNext, pEnv );
            if( szT && hb_stricmp( szT, "NUMERIC" ) == 0 )
            {
               hb_snprintf( szMsg, sizeof( szMsg ),
                            "putting NUMERIC, a decimal, into \"%s\" of '%s', a whole number",
                            pKey->value.asString.string, szDecl );
               hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
               continue;
            }
         }
         hb_snprintf( szInto, sizeof( szInto ), "putting %%s into \"%s\" of '%s'",
                      pKey->value.asString.string, szDecl );
         hb_astDeclCheckExpr( szType, pItem->pNext, pEnv, szFile, iLine, szName, szInto );
      }
      for( i = 1; i <= nKeys && i <= 160; i++ )
         if( ! afSeen[ i - 1 ] && ! hb_astShapeKeyOptional( pEnv->pRefTab, szDecl, i ) )
         {
            if( ! nMissing++ )
               szFirst = hb_astRecordFieldName( pEnv->pRefTab, szDecl, i );
         }
      if( nMissing == 1 )
      {
         hb_snprintf( szMsg, sizeof( szMsg ), "a literal without the key \"%s\" of SHAPE %s",
                      szFirst ? szFirst : "?", szDecl );
         hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
      }
      else if( nMissing > 1 )
      {
         hb_snprintf( szMsg, sizeof( szMsg ),
                      "a literal without %d keys of SHAPE %s, the first \"%s\"",
                      nMissing, szDecl, szFirst ? szFirst : "?" );
         hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
      }
      return;
   }
   if( pExpr->ExprType == HB_ET_HASH && hb_astHashValueType( szDecl ) )
   {
      /* `{ k => v, … }` for a typed hash: each value under the value type
         (the keys' kind is the name's business, W0035, and the declaration
         agrees with the name: hb_astDeclareVar) */
      const char * szVal = hb_astHashValueType( szDecl );
      char szInto[ 192 ];
      hb_snprintf( szInto, sizeof( szInto ), "putting %%s into '%s'",
                   szName ? szName : "a hash" );
      for( pItem = pExpr->value.asList.pExprList; pItem && pItem->pNext;
           pItem = pItem->pNext->pNext )
         hb_astDeclCheckExpr( szVal, pItem->pNext, pEnv, szFile, iLine, szName, szInto );
      return;
   }
   hb_astDeclCheck( szDecl, hb_astInferExprType( pExpr, pEnv ), szFile, iLine,
                    szName, szWhat );
}

/* The type an assignment brings: szGiven when the caller knows it (a
   FOR EACH variable takes its array's element type), else the right
   side's — an ARRAY<T> plain ARRAY, since the target is undeclared. */
static const char * hb_astRhsType( PHB_EXPR pRHS, const char * szGiven,
                                   HB_TYPEENV * pEnv )
{
   return szGiven ? szGiven :
          hb_astUndeclared( hb_astInferExprType( pRHS, pEnv ) );
}

/* ---- The signature of a codeblock (plan C19) ----
   A `b` parameter is `dynamic` in C# unless its callers agree on the
   block they pass. A block literal's signature is BLOCK<P1,…|R>: each
   parameter's type by its name, the result LOGICAL for a comparison or
   a logical operator. A block with a parameter whose name says nothing,
   or whose result is not known to be a logical, has none. A variable carries the signature of the one literal it is
   given (HB_TYPEENV_ENTRY's szBlockSig); the call that passes the
   literal or the variable gives it to the parameter's slot
   (hb_refTabRefineParamType), whose type stays a block's for every
   other purpose. `{|...|}` has no fixed shape and gives none. */
static const char * hb_astBlockLiteralSig( PHB_EXPR pBlock )
{
   char szBuf[ 512 ];
   HB_SIZE nOff;
   PHB_CBVAR pVar;
   PHB_EXPR pLast;
   const char * szRes = "USUAL";

   if( ! pBlock || pBlock->ExprType != HB_ET_CODEBLOCK ||
       ( pBlock->value.asCodeblock.flags & HB_BLOCK_VPARAMS ) != 0 )
      return NULL;

   nOff = hb_snprintf( szBuf, sizeof( szBuf ), "BLOCK<" );
   for( pVar = pBlock->value.asCodeblock.pLocals; pVar; pVar = pVar->pNext )
   {
      const char * szType = hb_astInferType( pVar->szName, NULL );
      /* a parameter whose name says nothing: no delegate worth having */
      if( ! szType || ! *szType || strchr( szType, '|' ) || strchr( szType, ',' ) ||
          hb_stricmp( szType, "USUAL" ) == 0 )
         return NULL;
      if( nOff + strlen( szType ) + 4 >= sizeof( szBuf ) )
         return NULL;
      nOff += hb_snprintf( szBuf + nOff, sizeof( szBuf ) - nOff, "%s%s",
                           pVar == pBlock->value.asCodeblock.pLocals ? "" : ",", szType );
   }

   pLast = pBlock->value.asCodeblock.pExprList;
   while( pLast && pLast->pNext )
      pLast = pLast->pNext;
   while( pLast && ( pLast->ExprType == HB_ET_LIST || pLast->ExprType == HB_ET_ARGLIST ) &&
          pLast->value.asList.pExprList && ! pLast->value.asList.pExprList->pNext )
      pLast = pLast->value.asList.pExprList;
   if( pLast )
      switch( pLast->ExprType )
      {
         case HB_ET_LOGICAL:
         case HB_EO_OR:
         case HB_EO_AND:
         case HB_EO_NOT:
         case HB_EO_EQUAL:
         case HB_EO_EQ:
         case HB_EO_NE:
         case HB_EO_IN:
         case HB_EO_LT:
         case HB_EO_GT:
         case HB_EO_LE:
         case HB_EO_GE:
            szRes = "LOGICAL";
            break;
         default:
            break;
      }
   /* nor one whose result is not known: Func<…, dynamic> says little
      and every caller would repeat it */
   if( strcmp( szRes, "LOGICAL" ) != 0 || nOff + strlen( szRes ) + 3 >= sizeof( szBuf ) )
      return NULL;
   nOff += hb_snprintf( szBuf + nOff, sizeof( szBuf ) - nOff, "|%s>", szRes );
   return hb_astIntern( szBuf, nOff );
}

/* A block whose shape is another's or not known: the parameter given it
   is a plain block for good (hb_refTabRefineParamType) */
#define HB_BLOCKSIG_OTHER  "BLOCK<?>"

/* The signature of the block an expression gives, for the parameter it
   is passed to: a literal's, or the one a variable carries;
   HB_BLOCKSIG_OTHER for a block of no signature (a literal without one,
   a variable given several, a function's result); NULL where the scan
   has yet to say, the routine's own block parameter that no caller has
   typed or frozen, which a later pass settles. */
static const char * hb_astBlockExprSig( PHB_EXPR pExpr, HB_TYPEENV * pEnv )
{
   while( pExpr && ( pExpr->ExprType == HB_ET_LIST || pExpr->ExprType == HB_ET_ARGLIST ) &&
          pExpr->value.asList.pExprList && ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   if( ! pExpr )
      return NULL;
   if( pExpr->ExprType == HB_ET_CODEBLOCK )
   {
      const char * szSig = hb_astBlockLiteralSig( pExpr );
      return szSig ? szSig : HB_BLOCKSIG_OTHER;
   }
   if( pExpr->ExprType == HB_ET_VARIABLE )
   {
      const char * szName = pExpr->value.asSymbol.name;
      HB_TYPEENV_ENTRY * pEntry = hb_typeEnvEntry( pEnv, szName );
      if( pEntry && pEntry->szBlockSig && *pEntry->szBlockSig )
         return pEntry->szBlockSig;
      /* the routine's own parameter, never assigned here */
      if( pEntry && ! pEntry->szBlockSig && pEnv->pRefTab && pEnv->szFuncKey[ 0 ] )
      {
         int n = hb_refTabParamCount( pEnv->pRefTab, pEnv->szFuncKey ), i;
         for( i = 0; i < n; i++ )
         {
            const HB_REFPARAM * p = hb_refTabParam( pEnv->pRefTab, pEnv->szFuncKey, i );
            if( p && p->szName && hb_stricmp( p->szName, szName ) == 0 )
               return p->fConflict ? HB_BLOCKSIG_OTHER : NULL;
         }
      }
   }
   return HB_BLOCKSIG_OTHER;
}

/* A variable is given pRHS: the signature it carries from now on */
static void hb_astBlockSigAssign( const char * szVarName, PHB_EXPR pRHS, HB_TYPEENV * pEnv )
{
   HB_TYPEENV_ENTRY * pEntry = hb_typeEnvEntry( pEnv, szVarName );
   const char * szSig;

   if( ! pEntry || ! pRHS )
      return;
   /* a parameter given a block by its own routine */
   if( pEntry->szType && hb_stricmp( pEntry->szType, "BLOCK" ) == 0 &&
       pEnv->pRefTab && pEnv->szFuncKey[ 0 ] )
      hb_refTabBlockParamAssigned( pEnv->pRefTab, pEnv->szFuncKey, szVarName );
   szSig = hb_astBlockExprSig( pRHS, pEnv );
   if( ! szSig || strcmp( szSig, HB_BLOCKSIG_OTHER ) == 0 )
      szSig = "";
   if( ! pEntry->szBlockSig )
      pEntry->szBlockSig = szSig;
   else if( strcmp( pEntry->szBlockSig, szSig ) != 0 )
      pEntry->szBlockSig = "";
}

/* Try to propagate type for a variable assignment: of pRHS, or of a
   value of type szGiven */
static void hb_astPropagateVarAs( const char * szVarName, PHB_EXPR pRHS,
                                  const char * szGiven,
                                  HB_TYPEENV * pEnv, HB_BOOL * pfChanged )
{
   HB_TYPEENV_ENTRY * pEntry = hb_typeEnvEntry( pEnv, szVarName );
   const char * szCurType = pEntry ? pEntry->szType : NULL;

   hb_astBlockSigAssign( szVarName, pRHS, pEnv );

   /* a declared variable is what its declaration says (W0041 checks
      what is assigned to it) */
   if( pEntry && pEntry->fDeclared )
      return;

   /* `x` (and easipos `sx`) is the explicit USUAL marker: the author
      chose it because the variable legitimately holds different types
      across arms (`local xResult` in a polymorphic dispatcher). Locking
      it to whichever arm Pass 2 visits first misrepresents the function's
      return type and then W0024 fires at every other-typed caller. Treat
      the seeded USUAL as final for these names. */
   if( szCurType && strcmp( szCurType, "USUAL" ) == 0 )
   {
      const char * szPrefixType = hb_astInferFromPrefix( szVarName );
      if( szPrefixType && strcmp( szPrefixType, "USUAL" ) == 0 )
         return;
   }

   /* Refine when: unknown, USUAL (untyped), OBJECT (generic Hungarian
      `o` prefix), or a class the variable's own name seeded (weak hint
      — an `oServer := TCPClient():New()` assignment must be able to
      override the name-derived Server). OBJECT is upgradeable to a
      specific class name when the RHS is a constructor like
      `Transaction():New()`. */
   if( ! szCurType || strcmp( szCurType, "USUAL" ) == 0 ||
       strcmp( szCurType, "OBJECT" ) == 0 ||
       hb_astIsNameSeededClass( szVarName, szCurType ) )
   {
      const char * szNewType = hb_astRhsType( pRHS, szGiven, pEnv );
      /* OBJECT is the generic `o`-prefix fallback, strictly weaker than
         a concrete class: refining OBJECT -> Transaction is an upgrade,
         the reverse is not. Without this guard a name-seeded class is
         treated as overridable (see the condition above), so one
         assignment whose RHS infers OBJECT and another that infers the
         class ping-pong the slot forever — each write reports a change
         and pass 2 loops while fChanged. The fFrozen guard below only
         covers the USUAL <-> class case, not OBJECT <-> class.
         Reproduced by easiposx/fsplitpl.prg with FnSplitPLU's params
         still un-refined (oTransaction1:OBJECT) in the reftab. */
      if( szNewType && szCurType &&
          strcmp( szNewType, "OBJECT" ) == 0 &&
          hb_astIsClassType( szCurType ) )
         szNewType = NULL;
      /* A name naming a subclass given its parent keeps its class: the
         typed view (`oItemTranLine := oLine` after `oLine:nType ==
         ITEM`), a downcast the emitter casts. Any other class assigned
         still wins over the name (`oServer := TCPClient():New()`). */
      if( szNewType && hb_astIsNameSeededClass( szVarName, szCurType ) &&
          hb_astIsDowncast( szCurType, szNewType ) )
         szNewType = NULL;
      if( szNewType && ( ! szCurType || strcmp( szCurType, szNewType ) != 0 ) )
      {
         /* Only mark the fixed-point loop dirty when the env actually
            stored the new binding. Without this guard an overflowed
            env would report "changed" every iteration and the outer
            loop in hb_astPropagate would never terminate. */
         if( hb_typeEnvSet( pEnv, szVarName, szNewType ) )
            *pfChanged = HB_TRUE;
      }
   }
   /* An `a` name (ARRAY by its prefix) given a record, a FIXED array or a
      typed list (plan C12) is one: an array to Harbour and the name, a
      class, a C# array or a List<string> to C#, which must declare it so
      (`TableDef aDef = PluDef()`). A plain array given to it afterwards
      leaves it dynamic. */
   else if( strcmp( szCurType, "ARRAY" ) == 0 && s_pPropRefTab )
   {
      const char * szNewType = hb_astRhsType( pRHS, szGiven, pEnv );
      if( szNewType && ( hb_astIsTypedStorage( szNewType ) ||
                         hb_astIsRecordType( s_pPropRefTab, szNewType ) ) &&
          hb_typeEnvSet( pEnv, szVarName, szNewType ) )
         *pfChanged = HB_TRUE;
   }
   /* ...and frozen there: unfrozen, the next pass's write of the record,
      FIXED array or typed list would refine the USUAL back and the other
      write widen it again, and pass 2 would never end (a local given
      StrLenToArr()'s list and BuffTrailer()'s, ccprt.prg; test164) */
   else if( s_pPropRefTab && ( hb_astIsTypedStorage( szCurType ) ||
                               hb_astHashValueType( szCurType ) ||
                               hb_astIsRecordType( s_pPropRefTab, szCurType ) ) )
   {
      const char * szNewType = hb_astRhsType( pRHS, szGiven, pEnv );
      if( szNewType && hb_stricmp( szCurType, szNewType ) != 0 &&
          hb_stricmp( szNewType, "USUAL" ) != 0 &&
          hb_stricmp( szNewType, "OBJECT" ) != 0 &&
          hb_stricmp( szNewType, "NIL" ) != 0 &&
          hb_typeEnvFreezeMixed( pEnv, szVarName ) )
         *pfChanged = HB_TRUE;
   }
   /* Weak HASH (keys unknown) upgrades to a key-typed HASHC/HASHN
      observed on the RHS — a key-typed literal or a call returning
      one. Any non-family RHS leaves the declared HASH alone (same
      spirit as the x-prefix guard: `h` committed to hash-ness, only
      the key type is open). */
   else if( strcmp( szCurType, "HASH" ) == 0 )
   {
      const char * szNewType = hb_astRhsType( pRHS, szGiven, pEnv );
      const char * szMerged  = hb_astHashFamilyMerge( szCurType, szNewType );
      if( szMerged && strcmp( szMerged, szCurType ) != 0 )
      {
         if( hb_typeEnvSet( pEnv, szVarName, szMerged ) )
            *pfChanged = HB_TRUE;
      }
   }
   /* A different concrete class assigned over an existing one — a
      polymorphic builder (`oNew := FcnTranLine():New()` in one arm,
      `GenTranLine():New()` in another). Widen to the nearest common
      ancestor via the INHERIT edges — the same rule the RETURN-type and
      by-ref-param paths use — so the emitted local is the base class
      every sibling assignment upcasts to, not the first arm's narrow
      class (which the others then fail to convert to: CS0029). Unrelated
      classes fall back to USUAL (dynamic). Class names only, so numeric /
      hash / scalar locals keep their own merge rules above. */
   else if( s_pPropRefTab && hb_astIsClassType( szCurType ) )
   {
      const char * szNewType = hb_astRhsType( pRHS, szGiven, pEnv );
      if( szNewType && hb_astIsClassType( szNewType ) &&
          hb_stricmp( szCurType, szNewType ) != 0 )
      {
         const char * szAnc = NULL;
         const char * szUp  = szNewType;
         int iDepth;
         for( iDepth = 0; szUp && iDepth < 16; iDepth++ )
         {
            if( hb_refTabIsKindOf( s_pPropRefTab, szCurType, szUp ) )
            {
               szAnc = szUp;
               break;
            }
            szUp = hb_refTabClassParent( s_pPropRefTab, szUp );
         }
         if( szAnc )
         {
            /* Related classes — widen to the common ancestor. Left
               unfrozen: a third sibling may widen further up the
               chain (monotonic, terminates). */
            if( hb_stricmp( szCurType, szAnc ) != 0 &&
                hb_typeEnvSet( pEnv, szVarName, szAnc ) )
               *pfChanged = HB_TRUE;
         }
         else
         {
            /* Unrelated classes — park at USUAL and FREEZE, or the
               next fixed-point pass re-refines USUAL back to the
               first arm's class and the widening here flips it back:
               an oscillation that never converges. */
            if( hb_typeEnvFreeze( pEnv, szVarName, "USUAL" ) )
               *pfChanged = HB_TRUE;
         }
      }
   }
}

static void hb_astPropagateVar( const char * szVarName, PHB_EXPR pRHS,
                                HB_TYPEENV * pEnv, HB_BOOL * pfChanged )
{
   hb_astPropagateVarAs( szVarName, pRHS, NULL, pEnv, pfChanged );
}

/* Recursively walk a block and its nested structures for assignments */
/* Assignments nested in an expression (`Len( a := f() )`, `IF ( n :=
   At( … ) ) > 0`, `Foo( a := {} )`): each types its variable as the same
   assignment made a statement does (hb_astPropagateVar), or the C#
   declares the variable from its other assignments and the nested one
   fails to compile (PrintOrder()'s `Len( aOrderTypes := GetaOrderTypes() )`,
   a List<long> into a List<dynamic>). A codeblock's run when the block
   is evaluated and are left alone. fTop marks the statement's own
   expression, whose assignment hb_astPropagateBlock reads itself. */
static void hb_astPropagateNested( PHB_EXPR pExpr, HB_TYPEENV * pEnv, HB_BOOL * pfChanged,
                                   HB_BOOL fTop )
{
   if( ! pExpr )
      return;
   switch( pExpr->ExprType )
   {
      case HB_ET_FUNCALL:
         hb_astPropagateNested( pExpr->value.asFunCall.pParms, pEnv, pfChanged, HB_FALSE );
         return;
      case HB_ET_SEND:
         hb_astPropagateNested( pExpr->value.asMessage.pObject, pEnv, pfChanged, HB_FALSE );
         hb_astPropagateNested( pExpr->value.asMessage.pParms, pEnv, pfChanged, HB_FALSE );
         return;
      case HB_ET_LIST:
      case HB_ET_ARGLIST:
      case HB_ET_MACROARGLIST:
      case HB_ET_ARRAY:
      case HB_ET_HASH:
      case HB_ET_IIF:
      {
         PHB_EXPR p;
         for( p = pExpr->value.asList.pExprList; p; p = p->pNext )
            hb_astPropagateNested( p, pEnv, pfChanged, HB_FALSE );
         return;
      }
      case HB_ET_ARRAYAT:
         hb_astPropagateNested( pExpr->value.asList.pExprList, pEnv, pfChanged, HB_FALSE );
         hb_astPropagateNested( pExpr->value.asList.pIndex, pEnv, pfChanged, HB_FALSE );
         return;
      default:
         if( pExpr->ExprType >= HB_EO_POSTINC )
         {
            PHB_EXPR pLeft = pExpr->value.asOperator.pLeft;
            if( ! fTop && pExpr->ExprType == HB_EO_ASSIGN && pLeft &&
                pLeft->ExprType == HB_ET_VARIABLE )
               hb_astPropagateVar( pLeft->value.asSymbol.name,
                                   pExpr->value.asOperator.pRight, pEnv, pfChanged );
            hb_astPropagateNested( pLeft, pEnv, pfChanged, HB_FALSE );
            hb_astPropagateNested( pExpr->value.asOperator.pRight, pEnv, pfChanged, HB_FALSE );
         }
         return;
   }
}

static void hb_astPropagateBlock( PHB_AST_NODE pBlock, HB_TYPEENV * pEnv,
                                  HB_BOOL * pfChanged )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock )
      return;

   if( pBlock->type == HB_AST_BLOCK )
      pStmt = pBlock->value.asBlock.pFirst;
   else
      return;

   while( pStmt )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            if( pStmt->value.asExprStmt.pExpr )
            {
               PHB_EXPR pExpr = pStmt->value.asExprStmt.pExpr;
               if( pExpr->ExprType == HB_EO_ASSIGN &&
                   pExpr->value.asOperator.pLeft &&
                   pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE )
               {
                  hb_astPropagateVar(
                     pExpr->value.asOperator.pLeft->value.asSymbol.name,
                     pExpr->value.asOperator.pRight, pEnv, pfChanged );
               }
               /* `hb_default(@param, <expr>)` types param from its
                  default value — the idiom ORM helpers use to construct
                  their table param in-body (`hb_default(@oTableIndex,
                  ConstructORMTable(TableIndexDef()))`), which otherwise
                  leaves the param slot generic OBJECT and every
                  param:field read untyped. Routed through the same
                  refinement as a plain `:=`, so it only upgrades an
                  OBJECT/USUAL/unknown param, never overrides a
                  caller-established class. */
               else if( pExpr->ExprType == HB_ET_FUNCALL &&
                        pExpr->value.asFunCall.pFunName &&
                        pExpr->value.asFunCall.pFunName->ExprType ==
                           HB_ET_FUNNAME &&
                        pExpr->value.asFunCall.pFunName->value.asSymbol.name &&
                        hb_stricmp(
                           pExpr->value.asFunCall.pFunName->value.asSymbol.name,
                           "HB_DEFAULT" ) == 0 )
               {
                  PHB_EXPR pParms = pExpr->value.asFunCall.pParms;
                  PHB_EXPR pArg = ( pParms &&
                     ( pParms->ExprType == HB_ET_LIST ||
                       pParms->ExprType == HB_ET_ARGLIST ) )
                     ? pParms->value.asList.pExprList : pParms;
                  if( pArg && pArg->pNext )
                  {
                     const char * szVar = NULL;
                     if( pArg->ExprType == HB_ET_VARREF )
                        szVar = pArg->value.asSymbol.name;
                     else if( pArg->ExprType == HB_ET_REFERENCE &&
                              pArg->value.asReference &&
                              pArg->value.asReference->ExprType ==
                                 HB_ET_VARIABLE )
                        szVar = pArg->value.asReference->value.asSymbol.name;
                     if( szVar )
                        hb_astPropagateVar( szVar, pArg->pNext,
                                            pEnv, pfChanged );
                  }
               }
               hb_astPropagateNested( pExpr, pEnv, pfChanged, HB_TRUE );
            }
            break;

         case HB_AST_LOCAL:
         case HB_AST_STATIC:
            hb_astPropagateNested( pStmt->value.asVar.pInit, pEnv, pfChanged, HB_FALSE );
            break;

         case HB_AST_RETURN:
            hb_astPropagateNested( pStmt->value.asReturn.pExpr, pEnv, pfChanged, HB_FALSE );
            break;

         case HB_AST_FOR:
            hb_astPropagateNested( pStmt->value.asFor.pStart, pEnv, pfChanged, HB_FALSE );
            hb_astPropagateNested( pStmt->value.asFor.pEnd, pEnv, pfChanged, HB_FALSE );
            hb_astPropagateNested( pStmt->value.asFor.pStep, pEnv, pfChanged, HB_FALSE );
            /* FOR variable gets type from start expression */
            if( pStmt->value.asFor.szVar && pStmt->value.asFor.pStart )
               hb_astPropagateVar( pStmt->value.asFor.szVar,
                                   pStmt->value.asFor.pStart, pEnv, pfChanged );
            /* Recurse into FOR body */
            hb_astPropagateBlock( pStmt->value.asFor.pBody, pEnv, pfChanged );
            break;

         case HB_AST_FOREACH:
            /* FOR EACH variable: over a declared array (ARRAY<T>) it takes
               T, as an assignment of an element would; over anything else
               its type is unknown */
            {
               /* the variable and the array: one each (a list of one, the
                  variable a reference) */
               PHB_EXPR pVar = pStmt->value.asForEach.pVar;
               PHB_EXPR pEnum = pStmt->value.asForEach.pEnum;
               if( pVar && ( pVar->ExprType == HB_ET_ARGLIST || pVar->ExprType == HB_ET_LIST ) )
                  pVar = pVar->value.asList.pExprList && ! pVar->value.asList.pExprList->pNext ?
                         pVar->value.asList.pExprList : NULL;
               if( pEnum && ( pEnum->ExprType == HB_ET_ARGLIST || pEnum->ExprType == HB_ET_LIST ) )
                  pEnum = pEnum->value.asList.pExprList && ! pEnum->value.asList.pExprList->pNext ?
                          pEnum->value.asList.pExprList : NULL;
               if( pVar && pEnum &&
                   ( pVar->ExprType == HB_ET_VARIABLE || pVar->ExprType == HB_ET_VARREF ) )
               {
                  const char * szEnum = hb_astInferExprType( pEnum, pEnv );
                  const char * szElem = hb_astArrayElemType( szEnum );
                  if( ! szElem )
                     szElem = hb_astHashValueType( szEnum );   /* a typed hash's values */
                  if( szElem )
                     hb_astPropagateVarAs( pVar->value.asSymbol.name, NULL, szElem,
                                           pEnv, pfChanged );
                  /* W0046 (plan C12): a record has fields, not elements to
                     walk; the C# class has no enumerator */
                  if( pEnv->pRefTab && hb_astIsRecordType( pEnv->pRefTab, szEnum ) )
                  {
                     const char * szName = pEnum->ExprType == HB_ET_VARIABLE ?
                        pEnum->value.asSymbol.name : "a value";
                     char szKey[ 160 ];
                     hb_snprintf( szKey, sizeof( szKey ), "W0046:FOREACH:%s", szName );
                     if( ! hb_astOrmSeen( pStmt->iLine, szKey ) )
                        fprintf( stderr,
                           "hbtranspiler: %s(%d): warning W0046  FOR EACH over '%s', "
                           "a %s: a record has fields, not elements\n",
                           pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                           pStmt->iLine, szName, szEnum );
                  }
               }
            }
            hb_astPropagateBlock( pStmt->value.asForEach.pBody, pEnv, pfChanged );
            break;

         case HB_AST_DOWHILE:
            hb_astPropagateNested( pStmt->value.asWhile.pCondition, pEnv, pfChanged, HB_FALSE );
            hb_astPropagateBlock( pStmt->value.asWhile.pBody, pEnv, pfChanged );
            break;

         case HB_AST_IF:
            hb_astPropagateNested( pStmt->value.asIf.pCondition, pEnv, pfChanged, HB_FALSE );
            hb_astPropagateBlock( pStmt->value.asIf.pThen, pEnv, pfChanged );
            {
               PHB_AST_NODE pElseIf = pStmt->value.asIf.pElseIfs;
               while( pElseIf )
               {
                  hb_astPropagateNested( pElseIf->value.asElseIf.pCondition, pEnv, pfChanged,
                                         HB_FALSE );
                  hb_astPropagateBlock( pElseIf->value.asElseIf.pBody, pEnv, pfChanged );
                  pElseIf = pElseIf->pNext;
               }
            }
            hb_astPropagateBlock( pStmt->value.asIf.pElse, pEnv, pfChanged );
            break;

         case HB_AST_DOCASE:
            {
               PHB_AST_NODE pCase = pStmt->value.asDoCase.pCases;
               while( pCase )
               {
                  hb_astPropagateNested( pCase->value.asCase.pCondition, pEnv, pfChanged,
                                         HB_FALSE );
                  hb_astPropagateBlock( pCase->value.asCase.pBody, pEnv, pfChanged );
                  pCase = pCase->pNext;
               }
            }
            hb_astPropagateBlock( pStmt->value.asDoCase.pOtherwise, pEnv, pfChanged );
            break;

         case HB_AST_SWITCH:
            hb_astPropagateNested( pStmt->value.asSwitch.pSwitch, pEnv, pfChanged, HB_FALSE );
            {
               PHB_AST_NODE pCase = pStmt->value.asSwitch.pCases;
               while( pCase )
               {
                  hb_astPropagateBlock( pCase->value.asCase.pBody, pEnv, pfChanged );
                  pCase = pCase->pNext;
               }
            }
            hb_astPropagateBlock( pStmt->value.asSwitch.pDefault, pEnv, pfChanged );
            break;

         case HB_AST_BEGINSEQ:
            /* RECOVER USING v is an assignment the expressions never
               show: v takes whatever the BREAK carried. A name that
               commits to no type (x, or no prefix) is USUAL whatever it
               was initialised with — `LOCAL xGot := ""` was a string in
               C# and threw on a BREAK of 5. A Hungarian name keeps its
               type: a BREAK of another type is the lie W0024 is for. */
            if( pStmt->value.asSeq.szRecoverVar && pStmt->value.asSeq.pRecover )
            {
               const char * szRecVar = pStmt->value.asSeq.szRecoverVar;
               const char * szPrefix = hb_astInferFromPrefix( szRecVar );
               if( ( ! szPrefix || strcmp( szPrefix, "USUAL" ) == 0 ) &&
                   hb_typeEnvFreeze( pEnv, szRecVar, "USUAL" ) )
                  *pfChanged = HB_TRUE;
            }
            hb_astPropagateBlock( pStmt->value.asSeq.pBody, pEnv, pfChanged );
            hb_astPropagateBlock( pStmt->value.asSeq.pRecover, pEnv, pfChanged );
            hb_astPropagateBlock( pStmt->value.asSeq.pAlways, pEnv, pfChanged );
            break;

         case HB_AST_WITHOBJECT:
            hb_astPropagateBlock( pStmt->value.asWithObj.pBody, pEnv, pfChanged );
            break;

         default:
            break;
      }
      pStmt = pStmt->pNext;
   }
}

/* Current statement line for the observation walkers — set per
   statement in hb_astObserveBlock so expression-level marks carry a
   usable line without threading a parameter through every visit. */
static int s_iObserveLine = 0;

/* Mark the bare variables reachable through +,-,*,negate on the RHS of
   an assignment whose LHS is an INTEGER sink (member/field/param). The
   value is consumed in an integral context, so — absent a fractional
   or division disqualifier already recorded against them — those
   variables are themselves integral. Division / other shapes stop the
   descent: a divided value flowing into an int member is the genuine
   truncation W0029 exists to flag, not something to silently retype. */
static void hb_astMarkSinkVars( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return;
   switch( pExpr->ExprType )
   {
      case HB_ET_VARIABLE:
         hb_auditIntMark( pExpr->value.asSymbol.name, s_iObserveLine,
                          HB_INT_MARK_SINK );
         return;
      case HB_EO_PLUS:
      case HB_EO_MINUS:
      case HB_EO_MULT:
         hb_astMarkSinkVars( pExpr->value.asOperator.pLeft );
         hb_astMarkSinkVars( pExpr->value.asOperator.pRight );
         return;
      case HB_EO_NEGATE:
         hb_astMarkSinkVars( pExpr->value.asOperator.pLeft );
         return;
      default:
         if( ( pExpr->ExprType == HB_ET_LIST ||
               pExpr->ExprType == HB_ET_ARGLIST ) &&
             pExpr->value.asList.pExprList &&
             ! pExpr->value.asList.pExprList->pNext )
            hb_astMarkSinkVars( pExpr->value.asList.pExprList );
         return;
   }
}

/* Provably-integral expression: safe as the RHS of an assignment to a
   C#-int variable. Conservative — anything unproven is non-integral.
   Literals without a fractional part, calls that return INTEGER,
   INTEGER-typed variables, and +,-,*,++,-- combinations thereof
   qualify. Division never does (Harbour 5/2 = 2.5). */
static HB_BOOL hb_astExprIsIntegral( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                     const char * szSelf )
{
   if( ! pExpr )
      return HB_FALSE;
   switch( pExpr->ExprType )
   {
      case HB_ET_NUMERIC:
         return pExpr->value.asNum.NumType == HB_ET_LONG;
      case HB_ET_VARIABLE:
      {
         const char * szT;
         /* Self-reference in the RHS of the variable's own assignment
            (`nIdx := nIdx + 2`): if the variable ends up int, this is
            int arithmetic; if it doesn't, the disqualifier that stops
            it lies elsewhere. Either way the self-reference itself is
            not evidence against. */
         if( szSelf && hb_stricmp( pExpr->value.asSymbol.name,
                                   szSelf ) == 0 )
            return HB_TRUE;
         /* an `i` name (a file static's `si`) is a long whatever the
            routine's writes made of it so far: `siPos := i` read while
            `i` was still NUMERIC must not keep `i := siPos + 1` from
            proving `i` whole */
         if( hb_astIsIntegerName( pExpr->value.asSymbol.name ) )
            return HB_TRUE;
         szT = hb_astInferExprType( pExpr, pEnv );
         if( szT && hb_stricmp( szT, "INTEGER" ) == 0 )
            return HB_TRUE;
         /* a `#define` of a whole number in this file, which is in no
            defines map when none is given (a SWITCH's case labels) */
         {
            long l = 0;
            return hb_astFileDefineValue( pExpr->value.asSymbol.name, &l );
         }
      }
      case HB_ET_FUNCALL:
         if( pExpr->value.asFunCall.pFunName &&
             pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
         {
            const char * szFn =
               pExpr->value.asFunCall.pFunName->value.asSymbol.name;
            const char * szRet;
            /* An HbRuntime function hbfuncs.tab says returns a whole
               number (Len(), AScan(), Int(), Year() ...), or a user
               function whose return already resolved to INTEGER (its
               own index-shaped locals) — int-ness chains. */
            if( ! szFn )
               return HB_FALSE;
            if( hb_astIsWholeCall( pExpr, pEnv ) )
               return HB_TRUE;
            szRet = hb_refTabIsDefinedFunc( s_pPropRefTab, szFn ) ? NULL :
                    hb_funcTabReturnType( szFn );
            if( ! szRet )
               szRet = hb_typeEnvFuncReturnType( pEnv, szFn );
            return szRet && hb_stricmp( szRet, "INTEGER" ) == 0;
         }
         return HB_FALSE;
      case HB_EO_PLUS:
      case HB_EO_MINUS:
      case HB_EO_MULT:
         return hb_astExprIsIntegral( pExpr->value.asOperator.pLeft,
                                      pEnv, szSelf ) &&
                hb_astExprIsIntegral( pExpr->value.asOperator.pRight,
                                      pEnv, szSelf );
      case HB_EO_NEGATE:
      case HB_EO_PREINC:
      case HB_EO_PREDEC:
      case HB_EO_POSTINC:
      case HB_EO_POSTDEC:
         return hb_astExprIsIntegral( pExpr->value.asOperator.pLeft,
                                      pEnv, szSelf );
      case HB_ET_ALIASVAR:
         /* a file static, parsed as MEMVAR->name (`siLinePos + 1`): whole
            by its name, or by what it was given */
         if( pExpr->value.asAlias.pVar &&
             pExpr->value.asAlias.pVar->ExprType == HB_ET_VARIABLE &&
             hb_astIsIntegerName( pExpr->value.asAlias.pVar->value.asSymbol.name ) )
            return HB_TRUE;
         /* fallthrough */
      case HB_ET_SEND:
         /* A member/field read that resolves to INTEGER — an ORM
            int/long field (fieldtypes map) or an AS INTEGER member
            (Class::member reftab row). Without this a `nX := oClerk:nNo`
            initializer soft-disqualified nX from int candidacy, and the
            sink pass below couldn't chain int-ness through it. */
      {
         const char * szT = hb_astInferExprType( pExpr, pEnv );
         return szT && hb_stricmp( szT, "INTEGER" ) == 0;
      }
      case HB_ET_IIF:
         /* as integral as its two branches, as the emitter casts it
            (hb_csNeedsIntCast): `IIF( lSame, 0, oTransaction:iSaleCurrClkNo )` */
         if( pExpr->value.asList.pExprList && pExpr->value.asList.pExprList->pNext &&
             pExpr->value.asList.pExprList->pNext->pNext )
            return hb_astExprIsIntegral( pExpr->value.asList.pExprList->pNext, pEnv, NULL ) &&
                   hb_astExprIsIntegral( pExpr->value.asList.pExprList->pNext->pNext, pEnv, NULL );
         return HB_FALSE;
      default:
         return HB_FALSE;
   }
}

/* Count member sends on szVar inside an expression / block — the
   payoff weight for a branch-local typed view (audit TYPED-VIEW). */
static int hb_astCountSendsOnExpr( PHB_EXPR pExpr, const char * szVar )
{
   int n = 0;
   if( ! pExpr )
      return 0;
   switch( pExpr->ExprType )
   {
      case HB_ET_SEND:
         if( pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
             hb_stricmp( pExpr->value.asMessage.pObject->value.asSymbol.name,
                         szVar ) == 0 )
            n++;
         n += hb_astCountSendsOnExpr( pExpr->value.asMessage.pObject, szVar );
         n += hb_astCountSendsOnExpr( pExpr->value.asMessage.pParms, szVar );
         return n;
      case HB_ET_FUNCALL:
         return hb_astCountSendsOnExpr( pExpr->value.asFunCall.pParms, szVar );
      case HB_ET_ARRAYAT:
         return hb_astCountSendsOnExpr( pExpr->value.asList.pExprList, szVar ) +
                hb_astCountSendsOnExpr( pExpr->value.asList.pIndex, szVar );
      case HB_ET_LIST:
      case HB_ET_ARGLIST:
      case HB_ET_MACROARGLIST:
      case HB_ET_ARRAY:
      case HB_ET_HASH:
      case HB_ET_IIF:
      {
         PHB_EXPR pI = pExpr->value.asList.pExprList;
         for( ; pI; pI = pI->pNext )
            n += hb_astCountSendsOnExpr( pI, szVar );
         return n;
      }
      case HB_ET_CODEBLOCK:
      {
         PHB_EXPR pI = pExpr->value.asCodeblock.pExprList;
         for( ; pI; pI = pI->pNext )
            n += hb_astCountSendsOnExpr( pI, szVar );
         return n;
      }
      default:
         if( pExpr->ExprType >= HB_EO_POSTINC )
            return hb_astCountSendsOnExpr( pExpr->value.asOperator.pLeft, szVar ) +
                   hb_astCountSendsOnExpr( pExpr->value.asOperator.pRight, szVar );
         return 0;
   }
}

static int hb_astCountSendsOn( PHB_AST_NODE pBlock, const char * szVar )
{
   PHB_AST_NODE pStmt;
   int n = 0;
   if( ! pBlock || pBlock->type != HB_AST_BLOCK )
      return 0;
   for( pStmt = pBlock->value.asBlock.pFirst; pStmt; pStmt = pStmt->pNext )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            n += hb_astCountSendsOnExpr( pStmt->value.asExprStmt.pExpr, szVar );
            break;
         case HB_AST_RETURN:
            n += hb_astCountSendsOnExpr( pStmt->value.asReturn.pExpr, szVar );
            break;
         case HB_AST_QOUT:
         case HB_AST_QQOUT:
            n += hb_astCountSendsOnExpr( pStmt->value.asQOut.pExprList, szVar );
            break;
         case HB_AST_LOCAL:
         case HB_AST_STATIC:
         case HB_AST_PUBLIC:
         case HB_AST_PRIVATE:
            n += hb_astCountSendsOnExpr( pStmt->value.asVar.pInit, szVar );
            break;
         case HB_AST_IF:
            n += hb_astCountSendsOnExpr( pStmt->value.asIf.pCondition, szVar );
            n += hb_astCountSendsOn( pStmt->value.asIf.pThen, szVar );
            {
               PHB_AST_NODE pE = pStmt->value.asIf.pElseIfs;
               for( ; pE; pE = pE->pNext )
               {
                  n += hb_astCountSendsOnExpr( pE->value.asElseIf.pCondition, szVar );
                  n += hb_astCountSendsOn( pE->value.asElseIf.pBody, szVar );
               }
            }
            n += hb_astCountSendsOn( pStmt->value.asIf.pElse, szVar );
            break;
         case HB_AST_DOWHILE:
            n += hb_astCountSendsOnExpr( pStmt->value.asWhile.pCondition, szVar );
            n += hb_astCountSendsOn( pStmt->value.asWhile.pBody, szVar );
            break;
         case HB_AST_FOR:
            n += hb_astCountSendsOn( pStmt->value.asFor.pBody, szVar );
            break;
         case HB_AST_FOREACH:
            n += hb_astCountSendsOn( pStmt->value.asForEach.pBody, szVar );
            break;
         default:
            break;
      }
   }
   return n;
}

/* TYPED-VIEW audit: a branch guarded by `oVar:<disc> == <CONST>` whose
   body sends messages to the same dynamic (OBJECT/USUAL) oVar is a
   candidate for a branch-local typed view — `local o<Class>; 
   o<Class> := oVar` at the branch top gives compile-checked member
   access via the name-matches-class convention. Handles a bare EQ
   condition and drills into .OR. chains for the first EQ. */
static void hb_astAuditTypedView( PHB_EXPR pCond, PHB_AST_NODE pBody,
                                  HB_TYPEENV * pEnv, int iLine )
{
   PHB_EXPR pEq = pCond;
   PHB_EXPR pRecv, pRhs;
   const char * szVar;
   const char * szT;
   int nSends;

   if( ! hb_auditActive() || ! pBody )
      return;
   /* unwrap parens / drill OR chains */
   while( pEq )
   {
      if( ( pEq->ExprType == HB_ET_LIST || pEq->ExprType == HB_ET_ARGLIST ) &&
          pEq->value.asList.pExprList && ! pEq->value.asList.pExprList->pNext )
         pEq = pEq->value.asList.pExprList;
      else if( pEq->ExprType == HB_EO_OR || pEq->ExprType == HB_EO_AND )
         pEq = pEq->value.asOperator.pLeft;
      else
         break;
   }
   if( ! pEq || ( pEq->ExprType != HB_EO_EQ &&
                  pEq->ExprType != HB_EO_EQUAL ) )
      return;
   if( ! pEq->value.asOperator.pLeft ||
       pEq->value.asOperator.pLeft->ExprType != HB_ET_SEND )
      return;
   pRecv = pEq->value.asOperator.pLeft->value.asMessage.pObject;
   pRhs  = pEq->value.asOperator.pRight;
   if( ! pRecv || pRecv->ExprType != HB_ET_VARIABLE )
      return;
   szVar = pRecv->value.asSymbol.name;
   /* Sends on Self are typed by the enclosing class already — a
      branch-local view has nothing to add. */
   if( hb_stricmp( szVar, "Self" ) == 0 )
      return;
   szT = hb_astInferExprType( pRecv, pEnv );
   if( szT && hb_stricmp( szT, "OBJECT" ) != 0 &&
       hb_stricmp( szT, "USUAL" ) != 0 )
      return;   /* already concretely typed */
   nSends = hb_astCountSendsOn( pBody, szVar );
   if( nSends >= 2 )
   {
      char szDetail[ 160 ];
      const char * szDisc =
         pEq->value.asOperator.pLeft->value.asMessage.szMessage;
      const char * szConst =
         ( pRhs && pRhs->ExprType == HB_ET_VARIABLE )
            ? pRhs->value.asSymbol.name : "<const>";
      hb_snprintf( szDetail, sizeof( szDetail ),
         "branch on :%s == %s; %d dynamic sends to '%s' in body",
         szDisc ? szDisc : "?", szConst, nSends, szVar );
      hb_auditEmit( "TYPED-VIEW", pEnv->szFile, iLine, szVar, szDetail,
         "branch-local typed view: local o<Class> := var at branch top" );
   }
}

/* ================================================================
 * Hash key-type observation (Pass 2 companion)
 *
 * Walks every expression in the body looking for `h[idx]` subscripts
 * whose base variable the env currently types as weak HASH. A known
 * index type upgrades the binding: NUMERIC → HASHN, STRING → HASHC.
 * Statement coverage mirrors hb_astRefineBlock; runs inside the Pass 2
 * fixed-point loop so an upgrade feeds later inference (and further
 * upgrades) until stable. File statics resolve through the Hungarian
 * fallback and get their env binding created here — that only serves
 * intra-function consistency; the cross-function registry upgrade for
 * their declarations happens at emit (gencsharp observation pre-pass).
 * ================================================================ */

/* W0037's test: does Self, inside a method of pEnv->szSelfClass, send a
   message that neither the class nor an ancestor declares? False (say
   nothing) outside a method, for the messages every object answers
   (HBObject's and the VM's own), for a class that keeps members in a
   dynamic bag (::&(name) - SQLtTable's per-table fields, nId), and when
   the chain reaches a class the reftab does not know (a contrib or
   HwGUI parent, whose messages it cannot list). */
static HB_BOOL hb_astClassMessageUndeclared( HB_TYPEENV * pEnv, const char * szCls,
                                             const char * szMsg )
{
   static const char * s_aBuiltin[] = {
      "SUPER", "NEW", "INIT", "ERROR", "MSGNOTFOUND", "ISDERIVEDFROM",
      "ISKINDOF", "CLASS", "CLASSNAME", "CLASSH", "CLASSSEL", "EVAL",
      "EXEC", NULL };
   int i;

   if( ! pEnv->pRefTab || ! szCls || ! szCls[ 0 ] || ! szMsg || ! szMsg[ 0 ] ||
       ( szMsg[ 0 ] == '_' && szMsg[ 1 ] == '_' ) )
      return HB_FALSE;
   for( i = 0; s_aBuiltin[ i ]; i++ )
      if( hb_stricmp( szMsg, s_aBuiltin[ i ] ) == 0 )
         return HB_FALSE;

   for( i = 0; szCls && szCls[ 0 ] && i < 16; i++ )
   {
      char szKey[ 256 ];
      if( ! hb_refTabIsClass( pEnv->pRefTab, szCls ) ||
          hb_refTabIsClassDynamic( pEnv->pRefTab, szCls ) )
         return HB_FALSE;
      hb_snprintf( szKey, sizeof( szKey ), "%s::%s", szCls, szMsg );
      if( hb_refTabParamCount( pEnv->pRefTab, szKey ) >= 0 )
         return HB_FALSE;
      hb_snprintf( szKey, sizeof( szKey ), "%s::%s__%s", szCls, szCls, szMsg );
      if( hb_refTabParamCount( pEnv->pRefTab, szKey ) >= 0 )
         return HB_FALSE;
      szCls = hb_refTabClassParent( pEnv->pRefTab, szCls );
   }
   return i < 16;
}

/* The array functions, by the argument that is their array: Len(),
   AScan(), AEval(), AClone(), ASort(), ATail(), AAdd(), ASize(),
   hb_ADel(), hb_AIns(), AFill() take it first, ACopy() first and second */
static int hb_astArrayFuncArgs( const char * szFunc )
{
   static const char * s_aFirst[] = {
      "LEN", "ASCAN", "HB_ASCAN", "HB_RASCAN", "AEVAL", "ACLONE", "ASORT",
      "ATAIL", "AADD", "ASIZE", "HB_ADEL", "HB_AINS", "AFILL" };
   int i;
   if( ! szFunc )
      return 0;
   if( hb_stricmp( szFunc, "ACOPY" ) == 0 )
      return 2;
   for( i = 0; i < ( int ) HB_SIZEOFARRAY( s_aFirst ); i++ )
      if( hb_stricmp( szFunc, s_aFirst[ i ] ) == 0 )
         return 1;
   return 0;
}

/* W0046 (plan C12): a record given to an array function as its array. A
   record is a plain class in C#, with fields and no length or elements;
   the code reads a field, or the FIXED array that holds the records. */
static void hb_astRecordAsArrayCheck( PHB_EXPR pCall, HB_TYPEENV * pEnv )
{
   const char * szFunc = pCall->value.asFunCall.pFunName->value.asSymbol.name;
   PHB_EXPR pParms = pCall->value.asFunCall.pParms;
   PHB_EXPR pArg = ( pParms && ( pParms->ExprType == HB_ET_LIST ||
                                 pParms->ExprType == HB_ET_ARGLIST ) ) ?
                   pParms->value.asList.pExprList : pParms;
   int iArgs = hb_astArrayFuncArgs( szFunc );
   int i;

   for( i = 0; pArg && i < iArgs; i++, pArg = pArg->pNext )
   {
      const char * szRec = hb_astLeanArrayType( pArg, pEnv, 0 );
      if( szRec && hb_astIsRecordType( pEnv->pRefTab, szRec ) )
      {
         const char * szName = pArg->ExprType == HB_ET_VARIABLE ?
            pArg->value.asSymbol.name : "a value";
         char szKey[ 160 ];
         hb_snprintf( szKey, sizeof( szKey ), "W0046:%s:%s", szFunc, szName );
         if( ! hb_astOrmSeen( s_iObserveLine, szKey ) )
            fprintf( stderr,
               "hbtranspiler: %s(%d): warning W0046  '%s' is a %s, given to %s() "
               "as an array: a record has fields, not elements\n",
               pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
               s_iObserveLine, szName, szRec, szFunc );
      }
   }
}

/* EXACT-BLANKS follows a routine's locals: what each is given, noted as
   the observe walk meets the writes (the notes are defined with the
   audit, below) */
static void hb_astBlankNoteLocal( const char * szName );
static void hb_astBlankNoteAssign( const char * szName, PHB_EXPR pRhs, HB_TYPEENV * pEnv );
static void hb_astBlankNoteUnknown( const char * szName );

static void hb_astObserveExpr( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                               HB_BOOL * pfChanged )
{
   if( ! pExpr )
      return;

   switch( pExpr->ExprType )
   {
      case HB_ET_ARRAYAT:
      {
         PHB_EXPR pBase = pExpr->value.asList.pExprList;
         PHB_EXPR pIdx  = pExpr->value.asList.pIndex;
         const char * szTarget = hb_astTargetName( pBase );
         /* the name declares the key type: a key of the other kind is
            W0035, and never upgrades an `h` name to numeric keys */
         if( szTarget && pIdx && hb_astHashNameKeys( szTarget ) )
            hb_astHashKeyCheck( szTarget,
               hb_astKeyKind( hb_astInferExprType( pIdx, pEnv ) ),
               pEnv->szFile, s_iObserveLine, HB_FALSE );
         /* W0036: an `x` name says nothing of array or hash, and a key
            that is not a string does not decide it — the source says,
            by assigning it to an a<...> / h<...> / hn<...> name where
            it knows (a ValType() branch); a hash whose keys may be of
            either kind is read with hb_HGet(), which takes any key
            (ormtestsuite.prg's LangValuesEqual()) */
         else if( szTarget && pIdx &&
                  ( ( szTarget[ 0 ] == 'x' && szTarget[ 1 ] >= 'A' &&
                      szTarget[ 1 ] <= 'Z' ) ||
                    ( szTarget[ 0 ] == 's' && szTarget[ 1 ] == 'x' &&
                      szTarget[ 2 ] >= 'A' && szTarget[ 2 ] <= 'Z' ) ) )
         {
            const char * szBase = hb_astInferExprType( pBase, pEnv );
            if( ! ( szBase && ( strcmp( szBase, "ARRAY" ) == 0 ||
                                hb_astIsHashFamily( szBase ) ) ) &&
                hb_astKeyKind( hb_astInferExprType( pIdx, pEnv ) ) != 'C' )
            {
               char szKey[ 160 ];
               hb_snprintf( szKey, sizeof( szKey ), "W0036:%s", szTarget );
               if( ! hb_astOrmSeen( s_iObserveLine, szKey ) )
                  fprintf( stderr,
                     "hbtranspiler: %s(%d): warning W0036  '%s' is "
                     "subscripted, but an x name says neither array nor "
                     "hash: assign it to an a<...>, h<...> or hn<...> "
                     "name where the code knows which, or read a hash "
                     "that may have either kind of key with hb_HGet()\n",
                     pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                     s_iObserveLine, szTarget );
            }
         }
         /* W0046 (plan C12): a record's elements are its fields, each a
            C# member reached by a constant position, a literal or a
            #define; a subscript the scan cannot resolve, or one past
            the last field, has no member to go to (the record is a
            plain class, with no indexer: Alex, 2026-10-17) */
         if( pBase && pIdx && pEnv->pRefTab )
         {
            const char * szRec = hb_astLeanArrayType( pBase, pEnv, 0 );
            if( szRec && hb_astIsRecordType( pEnv->pRefTab, szRec ) )
            {
               long l = hb_astConstIndex( pIdx );
               int  n = hb_astRecordFieldCount( pEnv->pRefTab, szRec );
               if( l <= 0 || l > n )
               {
                  /* the record by name, or as an element of the array
                     it was read from (`aRows[ i ][ n ]`) */
                  const char * szWhat = szTarget;
                  char szElemOf[ 160 ];
                  char szKey[ 160 ];
                  if( ! szWhat && pBase->ExprType == HB_ET_ARRAYAT &&
                      hb_astTargetName( pBase->value.asList.pExprList ) )
                  {
                     hb_snprintf( szElemOf, sizeof( szElemOf ), "an element of '%s'",
                                  hb_astTargetName( pBase->value.asList.pExprList ) );
                     szWhat = szElemOf;
                  }
                  if( ! szWhat )
                     szWhat = "a value";
                  hb_snprintf( szKey, sizeof( szKey ), "W0046:%s", szWhat );
                  if( ! hb_astOrmSeen( s_iObserveLine, szKey ) )
                  {
                     if( l <= 0 )
                        fprintf( stderr,
                           "hbtranspiler: %s(%d): warning W0046  %s%s%s is a %s, "
                           "read by a subscript that is not a constant: a record's "
                           "elements are its fields, each at a literal or #define "
                           "position\n",
                           pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                           s_iObserveLine, szTarget ? "'" : "", szWhat,
                           szTarget ? "'" : "", szRec );
                     else
                        fprintf( stderr,
                           "hbtranspiler: %s(%d): warning W0046  %s%s%s is a %s of "
                           "%d fields, read at position %ld\n",
                           pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                           s_iObserveLine, szTarget ? "'" : "", szWhat,
                           szTarget ? "'" : "", szRec, n, l );
                  }
               }
            }
         }
         /* W0046 for a shape: a key it does not declare has no field to
            go to, and Harbour's hash would not have it either */
         if( pBase && pIdx && pIdx->ExprType == HB_ET_STRING && pEnv->pRefTab )
         {
            const char * szShape = hb_astLeanArrayType( pBase, pEnv, 0 );
            if( szShape && hb_astIsShapeType( pEnv->pRefTab, szShape ) &&
                ! hb_astShapeIndexPos( pEnv->pRefTab, szShape, pIdx ) )
            {
               char szKey[ 200 ];
               hb_snprintf( szKey, sizeof( szKey ), "W0046:%s:%s", szShape,
                            pIdx->value.asString.string );
               if( ! hb_astOrmSeen( s_iObserveLine, szKey ) )
                  fprintf( stderr,
                     "hbtranspiler: %s(%d): warning W0046  %s%s%s is a %s, a shape "
                     "that declares no key \"%s\"\n",
                     pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                     s_iObserveLine, szTarget ? "'" : "", szTarget ? szTarget : "a value",
                     szTarget ? "'" : "", szShape, pIdx->value.asString.string );
            }
         }
         if( pBase && pBase->ExprType == HB_ET_VARIABLE && pIdx &&
             ! hb_astHashNameKeys( pBase->value.asSymbol.name ) )
         {
            const char * szBase =
               hb_astInferExprType( pBase, pEnv );
            if( szBase && strcmp( szBase, "HASH" ) == 0 )
            {
               const char * szIdx = hb_astInferExprType( pIdx, pEnv );
               const char * szKeyed = NULL;
               if( szIdx && strcmp( szIdx, "NUMERIC" ) == 0 )
                  szKeyed = "HASHN";
               else if( szIdx && strcmp( szIdx, "STRING" ) == 0 )
                  szKeyed = "HASHC";
               if( szKeyed &&
                   hb_typeEnvSet( pEnv, pBase->value.asSymbol.name,
                                  szKeyed ) )
                  *pfChanged = HB_TRUE;
            }
         }
         /* A NUMERIC variable in index position is an int-emission
            candidate (subscript of array OR hash). */
         if( pIdx && pIdx->ExprType == HB_ET_VARIABLE )
         {
            const char * szIdxT = hb_astInferExprType( pIdx, pEnv );
            if( szIdxT && ( strcmp( szIdxT, "NUMERIC" ) == 0 ||
                            strcmp( szIdxT, "INTEGER" ) == 0 ) )
               hb_auditIntMark( pIdx->value.asSymbol.name,
                                s_iObserveLine, HB_INT_MARK_INDEX );
         }
         hb_astObserveExpr( pBase, pEnv, pfChanged );
         hb_astObserveExpr( pIdx,  pEnv, pfChanged );
         break;
      }

      case HB_ET_FUNCALL:
         if( pEnv->pRefTab && pExpr->value.asFunCall.pFunName &&
             pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
            hb_astRecordAsArrayCheck( pExpr, pEnv );
         hb_astObserveExpr( pExpr->value.asFunCall.pParms, pEnv, pfChanged );
         break;

      case HB_ET_SEND:
         /* W0032 — a message send on a variable whose name claims a
            scalar type (aLine:nType — arrays don't receive sends) is
            a naming-contract violation: the variable actually holds
            an object and its stale Hungarian poisons inference at
            every call site it feeds. Near-zero false positives.
            Promoted from the NAME-CONTRACT audit category (the W0021
            graduation pattern): every instance has a definite fix —
            rename to o<...>. The audit row remains as the structured
            mirror. */
         if( pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
             pExpr->value.asMessage.szMessage )
         {
            PHB_EXPR pRecv = pExpr->value.asMessage.pObject;
            const char * szT = hb_astInferExprType( pRecv, pEnv );
            /* __enum* are Harbour's FOR-EACH enumerator messages —
               valid on any iteration variable, not a naming clue. */
            if( hb_astIsScalarTag( szT ) &&
                strncmp( pExpr->value.asMessage.szMessage, "__enum", 6 )
                   != 0 )
            {
               char szDetail[ 160 ];
               hb_snprintf( szDetail, sizeof( szDetail ),
                  "name claims %s but receives send ':%s' — holds an "
                  "object", szT, pExpr->value.asMessage.szMessage );
               if( ! hb_astOrmSeen( s_iObserveLine,
                                    pRecv->value.asSymbol.name ) )
                  fprintf( stderr,
                     "hbtranspiler: %s(%d): warning W0032  "
                     "'%s' %s — rename to o<...> (soft-typing "
                     "contract)\n",
                     pEnv->szFile ? hb_strCollapsePath( pEnv->szFile )
                                  : "?",
                     s_iObserveLine, pRecv->value.asSymbol.name,
                     szDetail );
               hb_auditEmit( "NAME-CONTRACT", pEnv->szFile,
                  s_iObserveLine, pRecv->value.asSymbol.name, szDetail,
                  "rename to o<...> (soft-typing contract)" );
            }
         }
         /* W0037 — Self sends a message neither its class nor an ancestor
            declares, on classes that keep no members in a dynamic bag:
            Harbour raises "No exported method" when it runs, C# routes it
            through ((dynamic)this) and throws there. easizvt.prg's
            ReadCard(), ActivateCardReader() and AbortCommand() sent to
            ::oEasiZVT, a member the class calls oEasiZVTProxy. The scan's
            last pass decides, as for W0018: an ancestor whose file is
            scanned later has no rows yet in the first. */
         if( pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
             hb_stricmp( pExpr->value.asMessage.pObject->value.asSymbol.name,
                         "Self" ) == 0 &&
             pExpr->value.asMessage.szMessage &&
             hb_astClassMessageUndeclared( pEnv, pEnv->szSelfClass,
                                           pExpr->value.asMessage.szMessage ) )
         {
            char szKey[ 160 ];
            hb_snprintf( szKey, sizeof( szKey ), "W0037:%s",
                         pExpr->value.asMessage.szMessage );
            if( ! hb_astOrmSeen( s_iObserveLine, szKey ) )
               fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0037  '%s:%s' — neither "
                  "%s nor an ancestor declares it (Harbour: No exported "
                  "method at run time)\n",
                  pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                  s_iObserveLine, pEnv->szSelfClass,
                  pExpr->value.asMessage.szMessage, pEnv->szSelfClass );
         }
         /* W0047 — a message sent to an element of a list of a class,
            which neither that class nor an ancestor declares: a member of
            a subclass. The list is a List<X>, so C# has no such member on
            the element; the element goes to a variable named or declared
            for the subclass first (`oItemTranLine := aBuffer[ i ]`), or
            through a function that returns it as one. */
         if( pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_ARRAYAT &&
             pExpr->value.asMessage.szMessage )
         {
            const char * szElem = hb_astInferExprType( pExpr->value.asMessage.pObject, pEnv );
            if( szElem && ! hb_astIsArrayType( szElem ) &&
                hb_refTabIsListClass( ( PHB_REFTAB ) pEnv->pRefTab, szElem ) &&
                hb_astClassMessageUndeclared( pEnv, szElem, pExpr->value.asMessage.szMessage ) )
            {
               char szKey[ 200 ];
               hb_snprintf( szKey, sizeof( szKey ), "W0047:%s:%s", szElem,
                            pExpr->value.asMessage.szMessage );
               if( ! hb_astOrmSeen( s_iObserveLine, szKey ) )
                  fprintf( stderr,
                     "hbtranspiler: %s(%d): warning W0047  '%s' read off an "
                     "element of a list of %s, which does not declare it: "
                     "give the element to a variable named for the subclass "
                     "first\n",
                     pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                     s_iObserveLine, pExpr->value.asMessage.szMessage, szElem );
            }
         }
         hb_astObserveExpr( pExpr->value.asMessage.pObject, pEnv, pfChanged );
         hb_astObserveExpr( pExpr->value.asMessage.pParms,  pEnv, pfChanged );
         break;

      case HB_ET_VARREF:
         /* Passed by @: the callee slot merges toward decimal across
            callers, and C# `ref` demands exact type identity — an
            int local here would CS1620. Soft-disqualify. */
         hb_auditIntMark( pExpr->value.asSymbol.name,
                          s_iObserveLine, HB_INT_MARK_SOFT );
         hb_astBlankNoteUnknown( pExpr->value.asSymbol.name );   /* the callee writes it */
         break;

      case HB_ET_REFERENCE:
         if( pExpr->value.asReference &&
             pExpr->value.asReference->ExprType == HB_ET_VARIABLE )
            hb_auditIntMark( pExpr->value.asReference->value.asSymbol.name,
                             s_iObserveLine, HB_INT_MARK_SOFT );
         hb_astObserveExpr( pExpr->value.asReference, pEnv, pfChanged );
         break;

      case HB_ET_LIST:
      case HB_ET_ARGLIST:
      case HB_ET_MACROARGLIST:
      case HB_ET_ARRAY:
      case HB_ET_HASH:
      case HB_ET_IIF:
      {
         PHB_EXPR p = pExpr->value.asList.pExprList;
         while( p )
         {
            hb_astObserveExpr( p, pEnv, pfChanged );
            p = p->pNext;
         }
         break;
      }

      case HB_ET_CODEBLOCK:
      {
         PHB_EXPR p = pExpr->value.asCodeblock.pExprList;
         while( p )
         {
            hb_astObserveExpr( p, pEnv, pfChanged );
            p = p->pNext;
         }
         break;
      }

      default:
         if( ( pExpr->ExprType == HB_EO_ASSIGN || pExpr->ExprType == HB_EO_PLUSEQ ||
               pExpr->ExprType == HB_EO_MINUSEQ ) &&
             pExpr->value.asOperator.pLeft &&
             pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE )
         {
            /* what a local is given (EXACT-BLANKS); `+=` adds to it */
            if( pExpr->ExprType == HB_EO_ASSIGN )
               hb_astBlankNoteAssign( pExpr->value.asOperator.pLeft->value.asSymbol.name,
                                      pExpr->value.asOperator.pRight, pEnv );
            else
               hb_astBlankNoteUnknown( pExpr->value.asOperator.pLeft->value.asSymbol.name );
         }
         if( pExpr->ExprType == HB_EO_ASSIGN &&
             pExpr->value.asOperator.pLeft && pExpr->value.asOperator.pRight )
         {
            const char * szTarget =
               hb_astTargetName( pExpr->value.asOperator.pLeft );
            if( szTarget && hb_astHashNameKeys( szTarget ) )
               hb_astHashKeyCheck( szTarget,
                  hb_astHashKind( hb_astInferExprType(
                     pExpr->value.asOperator.pRight, pEnv ) ),
                  pEnv->szFile, s_iObserveLine, HB_TRUE );
         }
         if( pExpr->ExprType >= HB_EO_POSTINC )
         {
            /* READING an int in a division is fine since the emitter
               forces decimal division when both operands are C#-
               integral ((decimal)a / b — hb_csExprIsCsIntegral), so
               division operands no longer lose int candidacy. What
               still disqualifies is WRITING a fractional value into
               the variable: a fractional-literal assignment, an
               assignment whose RHS is a division result, and the
               /= %= ^= compounds below. Any other assignment whose
               RHS isn't provably integral is a soft disqualifier:
               the variable stays decimal but only the audit reports
               it. */
            if( ( pExpr->ExprType == HB_EO_ASSIGN ||
                       pExpr->ExprType == HB_EO_PLUSEQ ||
                       pExpr->ExprType == HB_EO_MINUSEQ ||
                       pExpr->ExprType == HB_EO_MULTEQ ) &&
                     pExpr->value.asOperator.pLeft &&
                     pExpr->value.asOperator.pLeft->ExprType ==
                        HB_ET_VARIABLE &&
                     pExpr->value.asOperator.pRight )
            {
               PHB_EXPR pRhs = pExpr->value.asOperator.pRight;
               const char * szLhs =
                  pExpr->value.asOperator.pLeft->value.asSymbol.name;
               if( ( pRhs->ExprType == HB_ET_NUMERIC &&
                     pRhs->value.asNum.NumType != HB_ET_LONG ) ||
                   pRhs->ExprType == HB_EO_DIV )
                  /* Fractional literal or a division result — the
                     "looks like an int but can't be" shape that
                     earns W0026 when index-used. */
                  hb_auditIntMark( szLhs, s_iObserveLine,
                                   HB_INT_MARK_HARD );
               else if( ! hb_astExprIsIntegral( pRhs, pEnv, szLhs ) )
                  hb_auditIntMark( szLhs, s_iObserveLine,
                                   HB_INT_MARK_SOFT );
            }
            /* Sink inference: `<intMember/field> := <expr>` — the RHS
               flows into an INTEGER sink, so its bare variables are
               integral candidates (drains the W0029 pile at the root
               instead of casting at each write). Plain assignment only;
               compound results are decimal-shaped. */
            else if( pExpr->ExprType == HB_EO_ASSIGN &&
                     pExpr->value.asOperator.pLeft &&
                     pExpr->value.asOperator.pLeft->ExprType ==
                        HB_ET_SEND &&
                     pExpr->value.asOperator.pRight )
            {
               const char * szLT = hb_astInferExprType(
                  pExpr->value.asOperator.pLeft, pEnv );
               if( szLT && hb_stricmp( szLT, "INTEGER" ) == 0 )
                  hb_astMarkSinkVars( pExpr->value.asOperator.pRight );
            }
            else if( ( pExpr->ExprType == HB_EO_MODEQ ||
                       pExpr->ExprType == HB_EO_DIVEQ ||
                       pExpr->ExprType == HB_EO_EXPEQ ) &&
                     pExpr->value.asOperator.pLeft &&
                     pExpr->value.asOperator.pLeft->ExprType ==
                        HB_ET_VARIABLE )
               hb_auditIntMark(
                  pExpr->value.asOperator.pLeft->value.asSymbol.name,
                  s_iObserveLine, HB_INT_MARK_HARD );
            hb_astObserveExpr( pExpr->value.asOperator.pLeft,  pEnv, pfChanged );
            hb_astObserveExpr( pExpr->value.asOperator.pRight, pEnv, pfChanged );
         }
         break;
   }
}

static void hb_astObserveBlock( PHB_AST_NODE pNode, HB_TYPEENV * pEnv,
                                HB_BOOL * pfChanged )
{
   PHB_AST_NODE pStmt;

   if( ! pNode || pNode->type != HB_AST_BLOCK )
      return;

   pStmt = pNode->value.asBlock.pFirst;
   while( pStmt )
   {
      s_iObserveLine = pStmt->iLine;
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            hb_astObserveExpr( pStmt->value.asExprStmt.pExpr, pEnv, pfChanged );
            break;
         case HB_AST_RETURN:
            hb_astObserveExpr( pStmt->value.asReturn.pExpr, pEnv, pfChanged );
            break;
         case HB_AST_QOUT:
         case HB_AST_QQOUT:
            hb_astObserveExpr( pStmt->value.asQOut.pExprList, pEnv, pfChanged );
            break;
         case HB_AST_LOCAL:
         case HB_AST_STATIC:
         case HB_AST_PUBLIC:
         case HB_AST_PRIVATE:
            /* a LOCAL is followed for EXACT-BLANKS: its initializer is
               its first assignment */
            if( pStmt->type == HB_AST_LOCAL && pStmt->value.asVar.szName &&
                ! pStmt->value.asVar.fArrayDim )
            {
               hb_astBlankNoteLocal( pStmt->value.asVar.szName );
               if( pStmt->value.asVar.pInit )
                  hb_astBlankNoteAssign( pStmt->value.asVar.szName,
                                         pStmt->value.asVar.pInit, pEnv );
            }
            /* A declaration initializer is an assignment for
               int-candidacy purposes: fractional literal / division
               result = hard disqualifier, other non-integral = soft. */
            if( pStmt->value.asVar.szName && pStmt->value.asVar.pInit &&
                ! pStmt->value.asVar.fArrayDim &&
                hb_astHashNameKeys( pStmt->value.asVar.szName ) )
               hb_astHashKeyCheck( pStmt->value.asVar.szName,
                  hb_astHashKind( hb_astInferExprType(
                     pStmt->value.asVar.pInit, pEnv ) ),
                  pEnv->szFile, pStmt->iLine, HB_TRUE );
            if( pStmt->value.asVar.szName && pStmt->value.asVar.pInit &&
                ! pStmt->value.asVar.fArrayDim )
            {
               PHB_EXPR pInit = pStmt->value.asVar.pInit;
               if( ( pInit->ExprType == HB_ET_NUMERIC &&
                     pInit->value.asNum.NumType != HB_ET_LONG ) ||
                   pInit->ExprType == HB_EO_DIV )
                  hb_auditIntMark( pStmt->value.asVar.szName,
                                   pStmt->iLine, HB_INT_MARK_HARD );
               else if( ! hb_astExprIsIntegral( pInit, pEnv,
                                                pStmt->value.asVar.szName ) )
                  hb_auditIntMark( pStmt->value.asVar.szName,
                                   pStmt->iLine, HB_INT_MARK_SOFT );
            }
            hb_astObserveExpr( pStmt->value.asVar.pInit, pEnv, pfChanged );
            break;
         case HB_AST_IF:
            hb_astObserveExpr( pStmt->value.asIf.pCondition, pEnv, pfChanged );
            hb_astAuditTypedView( pStmt->value.asIf.pCondition,
                                  pStmt->value.asIf.pThen, pEnv,
                                  pStmt->iLine );
            hb_astObserveBlock( pStmt->value.asIf.pThen, pEnv, pfChanged );
            {
               PHB_AST_NODE p = pStmt->value.asIf.pElseIfs;
               while( p )
               {
                  hb_astObserveExpr( p->value.asElseIf.pCondition, pEnv, pfChanged );
                  hb_astAuditTypedView( p->value.asElseIf.pCondition,
                                        p->value.asElseIf.pBody, pEnv,
                                        p->iLine );
                  hb_astObserveBlock( p->value.asElseIf.pBody, pEnv, pfChanged );
                  p = p->pNext;
               }
            }
            hb_astObserveBlock( pStmt->value.asIf.pElse, pEnv, pfChanged );
            break;
         case HB_AST_DOWHILE:
            hb_astObserveExpr( pStmt->value.asWhile.pCondition, pEnv, pfChanged );
            hb_astObserveBlock( pStmt->value.asWhile.pBody, pEnv, pfChanged );
            break;
         case HB_AST_FOR:
            /* FOR variables are prime int candidates: C# emits
               `for (int i = <start>; ...)`, so the START must be
               provably integral (the end bound only appears in a
               comparison, where int widens to decimal for free); a
               fractional STEP is a hard disqualifier. */
            if( pStmt->value.asFor.szVar )
            {
               PHB_EXPR pStep = pStmt->value.asFor.pStep;
               HB_BOOL fFracStep = pStep &&
                  pStep->ExprType == HB_ET_NUMERIC &&
                  pStep->value.asNum.NumType != HB_ET_LONG;
               hb_auditIntMark( pStmt->value.asFor.szVar, pStmt->iLine,
                                HB_INT_MARK_INDEX );
               if( fFracStep )
                  hb_auditIntMark( pStmt->value.asFor.szVar,
                                   pStmt->iLine, HB_INT_MARK_HARD );
               else if( ! hb_astExprIsIntegral( pStmt->value.asFor.pStart,
                                                pEnv, NULL ) )
                  hb_auditIntMark( pStmt->value.asFor.szVar,
                                   pStmt->iLine, HB_INT_MARK_SOFT );
            }
            hb_astObserveExpr( pStmt->value.asFor.pStart, pEnv, pfChanged );
            hb_astObserveExpr( pStmt->value.asFor.pEnd,   pEnv, pfChanged );
            hb_astObserveExpr( pStmt->value.asFor.pStep,  pEnv, pfChanged );
            hb_astObserveBlock( pStmt->value.asFor.pBody, pEnv, pfChanged );
            break;
         case HB_AST_FOREACH:
            hb_astObserveExpr( pStmt->value.asForEach.pEnum, pEnv, pfChanged );
            hb_astObserveBlock( pStmt->value.asForEach.pBody, pEnv, pfChanged );
            break;
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE p = pStmt->value.asDoCase.pCases;
            while( p )
            {
               hb_astObserveExpr( p->value.asCase.pCondition, pEnv, pfChanged );
               hb_astObserveBlock( p->value.asCase.pBody, pEnv, pfChanged );
               p = p->pNext;
            }
            hb_astObserveBlock( pStmt->value.asDoCase.pOtherwise, pEnv, pfChanged );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE p = pStmt->value.asSwitch.pCases;
            /* A SWITCH subject is a soft int-disqualifier when a case
               label is not a whole number: C# demands case-label/subject
               type identity, and switch(long) on a `const decimal`
               define is CS0266 per label. With every label whole (a
               literal, a `const long` define) the subject may be. */
            if( pStmt->value.asSwitch.pSwitch &&
                pStmt->value.asSwitch.pSwitch->ExprType == HB_ET_VARIABLE )
            {
               PHB_AST_NODE pCase = p;
               HB_BOOL fWholeLabels = HB_TRUE;
               for( ; pCase && fWholeLabels; pCase = pCase->pNext )
                  if( pCase->value.asCase.pCondition &&
                      ! hb_astExprIsIntegral( pCase->value.asCase.pCondition, pEnv, NULL ) )
                     fWholeLabels = HB_FALSE;
               if( ! fWholeLabels )
                  hb_auditIntMark(
                     pStmt->value.asSwitch.pSwitch->value.asSymbol.name,
                     pStmt->iLine, HB_INT_MARK_SOFT );
            }
            hb_astObserveExpr( pStmt->value.asSwitch.pSwitch, pEnv, pfChanged );
            while( p )
            {
               hb_astObserveExpr( p->value.asCase.pCondition, pEnv, pfChanged );
               hb_astObserveBlock( p->value.asCase.pBody, pEnv, pfChanged );
               p = p->pNext;
            }
            hb_astObserveBlock( pStmt->value.asSwitch.pDefault, pEnv, pfChanged );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_astObserveBlock( pStmt->value.asSeq.pBody, pEnv, pfChanged );
            hb_astObserveBlock( pStmt->value.asSeq.pRecover, pEnv, pfChanged );
            hb_astObserveBlock( pStmt->value.asSeq.pAlways, pEnv, pfChanged );
            break;
         case HB_AST_WITHOBJECT:
            hb_astObserveExpr( pStmt->value.asWithObj.pObject, pEnv, pfChanged );
            hb_astObserveBlock( pStmt->value.asWithObj.pBody, pEnv, pfChanged );
            break;
         default:
            break;
      }
      pStmt = pStmt->pNext;
   }
}

/* Recursively collect RETURN expression types from a block. Tracks
   uninferrable returns separately: a function that has *some* known
   return type and *some* unknown one (e.g. `aADTFiles[1]` — array
   subscripts have no static element type) is genuinely polymorphic at
   the call site, and labelling it with only the known branch's type
   misleads W0024 at correctly-typed callers of the other branch. */
static void hb_astCollectReturnTypes( PHB_AST_NODE pBlock, HB_TYPEENV * pEnv,
                                      const char ** pszRetType, HB_BOOL * pfConflict,
                                      HB_BOOL * pfSawUnknown )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock || *pfConflict )
      return;

   if( pBlock->type != HB_AST_BLOCK )
      return;

   pStmt = pBlock->value.asBlock.pFirst;
   while( pStmt )
   {
      if( pStmt->type == HB_AST_RETURN && pStmt->value.asReturn.pExpr )
      {
         /* an undeclared function's result: an ARRAY<T> returns an ARRAY
            (a declared one's result is its declaration, hb_astPropagate) */
         const char * szType = hb_astUndeclared(
            hb_astInferExprType( pStmt->value.asReturn.pExpr, pEnv ) );
         if( szType )
         {
            if( *pszRetType == NULL )
               *pszRetType = szType;
            else if( strcmp( *pszRetType, szType ) != 0 )
            {
               /* Multiple RETURN types disagree — compatible if both
                  numeric, or both in the HASH key-type family (the
                  weak HASH yields to a key-typed HASHC/HASHN branch;
                  HASHC vs HASHN merges to NULL and conflicts). */
               const char * szHashMerge =
                  hb_astHashFamilyMerge( *pszRetType, szType );
               HB_BOOL fNumA =
                  strcmp( *pszRetType, "NUMERIC" ) == 0 ||
                  strcmp( *pszRetType, "INTEGER" ) == 0;
               HB_BOOL fNumB =
                  strcmp( szType, "NUMERIC" ) == 0 ||
                  strcmp( szType, "INTEGER" ) == 0;
               if( fNumA && fNumB )
                  /* Numeric family: INTEGER is a refinement of
                     NUMERIC; mixed returns widen quietly. */
                  *pszRetType = "NUMERIC";
               else if( szHashMerge )
                  *pszRetType = szHashMerge;
               else
               {
                  /* Related classes merge to their nearest common
                     ancestor (Transaction vs OldTransaction returns);
                     unrelated types conflict as before. */
                  const char * szAnc = NULL;
                  if( s_pPropRefTab )
                  {
                     const char * szUp = szType;
                     int iDepth;
                     for( iDepth = 0; szUp && iDepth < 16; iDepth++ )
                     {
                        if( hb_refTabIsKindOf( s_pPropRefTab,
                                               *pszRetType, szUp ) )
                        {
                           szAnc = szUp;
                           break;
                        }
                        szUp = hb_refTabClassParent( s_pPropRefTab, szUp );
                     }
                  }
                  if( szAnc )
                     *pszRetType = szAnc;
                  else
                     *pfConflict = HB_TRUE;
               }
            }
         }
         else
            *pfSawUnknown = HB_TRUE;
      }
      /* Recurse into nested structures */
      else if( pStmt->type == HB_AST_IF )
      {
         hb_astCollectReturnTypes( pStmt->value.asIf.pThen, pEnv, pszRetType, pfConflict, pfSawUnknown );
         {
            PHB_AST_NODE pElseIf = pStmt->value.asIf.pElseIfs;
            while( pElseIf )
            {
               hb_astCollectReturnTypes( pElseIf->value.asElseIf.pBody, pEnv, pszRetType, pfConflict, pfSawUnknown );
               pElseIf = pElseIf->pNext;
            }
         }
         hb_astCollectReturnTypes( pStmt->value.asIf.pElse, pEnv, pszRetType, pfConflict, pfSawUnknown );
      }
      else if( pStmt->type == HB_AST_DOWHILE )
         hb_astCollectReturnTypes( pStmt->value.asWhile.pBody, pEnv, pszRetType, pfConflict, pfSawUnknown );
      else if( pStmt->type == HB_AST_FOR )
         hb_astCollectReturnTypes( pStmt->value.asFor.pBody, pEnv, pszRetType, pfConflict, pfSawUnknown );
      else if( pStmt->type == HB_AST_FOREACH )
         hb_astCollectReturnTypes( pStmt->value.asForEach.pBody, pEnv, pszRetType, pfConflict, pfSawUnknown );
      else if( pStmt->type == HB_AST_DOCASE )
      {
         PHB_AST_NODE pCase = pStmt->value.asDoCase.pCases;
         while( pCase )
         {
            hb_astCollectReturnTypes( pCase->value.asCase.pBody, pEnv, pszRetType, pfConflict, pfSawUnknown );
            pCase = pCase->pNext;
         }
         hb_astCollectReturnTypes( pStmt->value.asDoCase.pOtherwise, pEnv, pszRetType, pfConflict, pfSawUnknown );
      }
      else if( pStmt->type == HB_AST_SWITCH )
      {
         PHB_AST_NODE pCase = pStmt->value.asSwitch.pCases;
         while( pCase )
         {
            hb_astCollectReturnTypes( pCase->value.asCase.pBody, pEnv, pszRetType, pfConflict, pfSawUnknown );
            pCase = pCase->pNext;
         }
         hb_astCollectReturnTypes( pStmt->value.asSwitch.pDefault, pEnv, pszRetType, pfConflict, pfSawUnknown );
      }
      else if( pStmt->type == HB_AST_BEGINSEQ )
      {
         hb_astCollectReturnTypes( pStmt->value.asSeq.pBody, pEnv, pszRetType, pfConflict, pfSawUnknown );
         hb_astCollectReturnTypes( pStmt->value.asSeq.pRecover, pEnv, pszRetType, pfConflict, pfSawUnknown );
      }

      pStmt = pStmt->pNext;
   }
}

/* ---- RETURN Self ------------------------------------------------------
   A method that returns only Self, or Self and NIL, is the receiver's
   own identity: Harbour's constructors (`METHOD New() ... RETURN Self`)
   and its chaining methods, and the device classes' Init(), which
   answers NIL when it cannot connect — 33 of those in EasiPOS. Its C#
   return type is the class it is declared in, where the inference alone
   says OBJECT, which is emitted as dynamic. A class-typed C# return
   takes null, so the NIL path needs nothing and its callers' `== nil`
   tests read as they did. Counting the kinds of RETURN keeps the rule
   honest: Self among returns of other kinds is not an identity. */

static HB_BOOL hb_astExprIsSelf( PHB_EXPR pExpr )
{
   return pExpr &&
          ( pExpr->ExprType == HB_ET_SELF ||
            ( pExpr->ExprType == HB_ET_VARIABLE &&
              pExpr->value.asSymbol.name &&
              hb_stricmp( pExpr->value.asSymbol.name, "Self" ) == 0 ) );
}

static void hb_astCountSelfReturns( PHB_AST_NODE pBlock,
                                    int * piSelf, int * piOther )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock || pBlock->type != HB_AST_BLOCK )
      return;

   pStmt = pBlock->value.asBlock.pFirst;
   while( pStmt )
   {
      if( pStmt->type == HB_AST_RETURN )
      {
         PHB_EXPR pRet = pStmt->value.asReturn.pExpr;
         if( hb_astExprIsSelf( pRet ) )
            ( *piSelf )++;
         /* NIL, and a bare RETURN, which is NIL: null in C#. */
         else if( pRet == NULL || pRet->ExprType == HB_ET_NIL )
            ;
         else
            ( *piOther )++;
      }
      else if( pStmt->type == HB_AST_IF )
      {
         PHB_AST_NODE pElseIf = pStmt->value.asIf.pElseIfs;
         hb_astCountSelfReturns( pStmt->value.asIf.pThen, piSelf, piOther );
         while( pElseIf )
         {
            hb_astCountSelfReturns( pElseIf->value.asElseIf.pBody, piSelf, piOther );
            pElseIf = pElseIf->pNext;
         }
         hb_astCountSelfReturns( pStmt->value.asIf.pElse, piSelf, piOther );
      }
      else if( pStmt->type == HB_AST_DOWHILE )
         hb_astCountSelfReturns( pStmt->value.asWhile.pBody, piSelf, piOther );
      else if( pStmt->type == HB_AST_FOR )
         hb_astCountSelfReturns( pStmt->value.asFor.pBody, piSelf, piOther );
      else if( pStmt->type == HB_AST_FOREACH )
         hb_astCountSelfReturns( pStmt->value.asForEach.pBody, piSelf, piOther );
      else if( pStmt->type == HB_AST_DOCASE )
      {
         PHB_AST_NODE pCase = pStmt->value.asDoCase.pCases;
         while( pCase )
         {
            hb_astCountSelfReturns( pCase->value.asCase.pBody, piSelf, piOther );
            pCase = pCase->pNext;
         }
         hb_astCountSelfReturns( pStmt->value.asDoCase.pOtherwise, piSelf, piOther );
      }
      else if( pStmt->type == HB_AST_SWITCH )
      {
         PHB_AST_NODE pCase = pStmt->value.asSwitch.pCases;
         while( pCase )
         {
            hb_astCountSelfReturns( pCase->value.asCase.pBody, piSelf, piOther );
            pCase = pCase->pNext;
         }
         hb_astCountSelfReturns( pStmt->value.asSwitch.pDefault, piSelf, piOther );
      }
      else if( pStmt->type == HB_AST_BEGINSEQ )
      {
         hb_astCountSelfReturns( pStmt->value.asSeq.pBody, piSelf, piOther );
         hb_astCountSelfReturns( pStmt->value.asSeq.pRecover, piSelf, piOther );
      }

      pStmt = pStmt->pNext;
   }
}

HB_BOOL hb_astReturnsSelfOrNil( PHB_AST_NODE pBody )
{
   int iSelf = 0, iOther = 0;

   hb_astCountSelfReturns( pBody, &iSelf, &iOther );
   return iSelf > 0 && iOther == 0;
}

/* ================================================================
 * Call-site parameter-type refinement
 *
 * After intra-function type propagation has converged, walk the body
 * one more time looking for FUNCALL/SEND nodes. For each argument
 * whose type we can now infer, call hb_refTabRefineParamType on the
 * callee's slot. If that returns HB_REFINE_CONFLICT, emit a one-shot
 * warning to stderr so the user can investigate.
 *
 * Requires the refTab to be present in the env. If pEnv->pRefTab is
 * NULL (e.g. legacy callers that don't have the table), this pass is
 * a no-op.
 * ================================================================ */

/* W0018 — a call passing more positional arguments than the callee
   declares. Harbour drops the extras silently; C# is CS1501. This
   lived in the -GS emitter only, so the -GF scan — the gate — could
   not see it: a merge brought ormsql's four-argument call to the
   three-parameter MakeSQLiteIndexes, the scan passed clean and only
   gen caught it. The walk visits every call site anyway, with the
   callee key already resolved (file-static row first; a typed
   receiver's `Class::Class__Method`), so the count compare happens
   here in both modes. A method the receiver's class only inherits
   has its row on the declaring ancestor — walked through the parent
   links for the check alone; refinement keeps keying on the class
   named. Variadic and called-with-spread rows take any trailing list.
   A row the scan has not registered yet (first pass, a callee in a
   later file) is silent this pass and fires on the next; the pipeline
   treats the LAST pass as authoritative for W0018, because the
   multi-definition arity fold can make an early-pass hit transient. */
/* The row a call's arguments go to: the callee's own, or for a method
   the receiver's class only inherits, the declaring ancestor's, found
   through the parent links (copied into szBuf); NULL while the scan has
   no row for it (the first pass, a callee in a later file). */
static const char * hb_astCallRowKey( const char * szCallee, HB_TYPEENV * pEnv,
                                      char * szBuf, HB_SIZE nBuf )
{
   const char * szSep;
   const char * szM;
   const char * szC;
   char szCls[ 128 ];
   HB_SIZE nCls;
   int i;

   if( ! szCallee || ! pEnv || ! pEnv->pRefTab )
      return NULL;
   if( hb_refTabParamCount( pEnv->pRefTab, szCallee ) >= 0 )
      return szCallee;
   szSep = strstr( szCallee, "::" );
   szM = szSep ? strstr( szSep + 2, "__" ) : NULL;
   if( ! szSep || ! szM )
      return NULL;
   nCls = ( HB_SIZE ) ( szSep - szCallee );
   if( nCls >= sizeof( szCls ) )
      return NULL;
   memcpy( szCls, szCallee, nCls );
   szCls[ nCls ] = '\0';
   szC = hb_refTabClassParent( pEnv->pRefTab, szCls );
   for( i = 0; szC && i < 16; i++ )
   {
      hb_snprintf( szBuf, nBuf, "%s::%s__%s", szC, szC, szM + 2 );
      if( hb_refTabParamCount( pEnv->pRefTab, szBuf ) >= 0 )
         return szBuf;
      szC = hb_refTabClassParent( pEnv->pRefTab, szC );
   }
   return NULL;
}

static void hb_astCheckArity( const char * szCallee, PHB_EXPR pParms,
                              HB_TYPEENV * pEnv, int iLine )
{
   const char * szKey;
   char szChain[ 256 ];
   int iDeclared, iPassed = 0, iPos = 0;
   PHB_EXPR pArg;

   if( ! szCallee || ! pParms || ! pEnv || ! pEnv->pRefTab )
      return;
   szKey = hb_astCallRowKey( szCallee, pEnv, szChain, sizeof( szChain ) );
   if( ! szKey )
      return;
   iDeclared = hb_refTabParamCount( pEnv->pRefTab, szKey );
   if( hb_refTabIsVariadic( pEnv->pRefTab, szKey ) ||
       hb_refTabIsCalledVarargs( pEnv->pRefTab, szKey ) )
      return;

   if( pParms->ExprType == HB_ET_LIST ||
       pParms->ExprType == HB_ET_ARGLIST ||
       pParms->ExprType == HB_ET_MACROARGLIST )
      pArg = pParms->value.asList.pExprList;
   else
      pArg = pParms;
   for( ; pArg; pArg = pArg->pNext, iPos++ )
      if( pArg->ExprType != HB_ET_NONE )
         iPassed = iPos + 1;   /* trailing gaps are not arguments */

   if( iPassed > iDeclared )
   {
      char szDedup[ 192 ];
      hb_snprintf( szDedup, sizeof( szDedup ), "W0018 %s", szKey );
      if( ! hb_astOrmSeen( iLine, szDedup ) )
         fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0018  "
                  "Call to '%s' passes %d args but declaration takes %d\n",
                  pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                  iLine, szKey, iPassed, iDeclared );
   }
}

/* A slot's type is a C# value type (decimal, long, bool, DateOnly,
   DateTime): its row's type, or its name's when the row has none. */
static HB_BOOL hb_astIsValueSlot( const HB_REFPARAM * pP )
{
   const char * sz;

   if( ! pP )
      return HB_FALSE;
   sz = ( pP->szType && *pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
        ? pP->szType : hb_astInferType( pP->szName, NULL );
   return sz && ( hb_stricmp( sz, "NUMERIC" ) == 0 || hb_stricmp( sz, "INTEGER" ) == 0 ||
                  hb_stricmp( sz, "LOGICAL" ) == 0 || hb_stricmp( sz, "DATE" ) == 0 ||
                  hb_stricmp( sz, "TIMESTAMP" ) == 0 );
}

/* `xValue`, `sxValue`: a name the Hungarian contract calls polymorphic,
   which may hold NIL. */
static HB_BOOL hb_astIsPolymorphicName( const char * sz )
{
   if( sz && ( sz[ 0 ] == 's' || sz[ 0 ] == 'S' ) && sz[ 1 ] == 'x' )
      sz++;
   return sz && sz[ 0 ] == 'x' && sz[ 1 ] >= 'A' && sz[ 1 ] <= 'Z';
}

/* The slots of row szKey a call leaves empty: past its last argument, a
   gap, an explicit NIL. Harbour passes NIL there, which the callee's
   DEFAULT takes; C# passes a value slot's zero, which W0043 watches
   for when the callee hands the slot on. A call that spreads `...`, or
   to a variadic row, says nothing. */
static void hb_astNoteOmitted( const char * szKey, PHB_EXPR pParms,
                               HB_TYPEENV * pEnv )
{
   PHB_EXPR pArg = NULL;
   int nDeclared, iPos = 0;

   if( ! szKey || ! pEnv->pRefTab ||
       hb_refTabIsVariadic( pEnv->pRefTab, szKey ) ||
       hb_refTabIsCalledVarargs( pEnv->pRefTab, szKey ) )
      return;
   nDeclared = hb_refTabParamCount( pEnv->pRefTab, szKey );
   if( nDeclared <= 0 )
      return;
   if( pParms && pParms->ExprType == HB_ET_MACROARGLIST )
      return;
   if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                   pParms->ExprType == HB_ET_ARGLIST ) )
      pArg = pParms->value.asList.pExprList;
   else
      pArg = pParms;
   for( ; pArg; pArg = pArg->pNext, iPos++ )
   {
      if( pArg->ExprType == HB_ET_ARGLIST && pArg->value.asList.reference )
         return;   /* `...` */
      if( iPos < nDeclared &&
          ( pArg->ExprType == HB_ET_NONE || pArg->ExprType == HB_ET_NIL ) )
         hb_refTabMarkOmitted( pEnv->pRefTab, szKey, iPos );
   }
   for( ; iPos < nDeclared; iPos++ )
      hb_refTabMarkOmitted( pEnv->pRefTab, szKey, iPos );
}

/* Argument iPos of a call to row szKey, against the slot's declared
   default, the two shapes in which Harbour's NIL reaches a DEFAULT and
   C#'s cannot (plan D20):
   W0043  the argument is a parameter of the routine being walked, a value
          slot with no default of its own that some caller leaves empty
          (pflag O) and the routine never reassigns: Harbour hands the
          callee NIL and its default applies, C# hands it the zero
          (MCNameNumber() gave MCNumber() 0, the receipt said POS 00).
          The fix is the same default declared on this parameter.
   W0044  the argument is an `x` name, which may hold NIL, and the slot's
          default is a constant the emitter puts on the C# signature (a
          by-value slot after the last by-ref one, pflag L): a NIL
          fails the run-time conversion there (FnOpenTable()'s xPanel to
          FSMTender()). The fix is to pass the value meant.
   Both are decided by the scan's last pass: O gathers over every caller,
   D and L arrive with the callee's own file. */
static void hb_astCheckOmittedDefault( const char * szKey, PHB_EXPR pArg,
                                       int iPos, HB_TYPEENV * pEnv, int iLine )
{
   const HB_REFPARAM * pSlot;
   const char * szName;
   char szDedup[ 320 ];
   int i, n;

   if( ! szKey || ! pArg || pArg->ExprType != HB_ET_VARIABLE || ! pEnv->pRefTab ||
       ! ( szName = pArg->value.asSymbol.name ) ||
       hb_refTabIsVariadic( pEnv->pRefTab, szKey ) )
      return;
   pSlot = hb_refTabParam( pEnv->pRefTab, szKey, iPos );
   if( ! pSlot || ! pSlot->fDeclDefault || ! hb_astIsValueSlot( pSlot ) )
      return;

   if( pEnv->szFuncKey[ 0 ] )
   {
      n = hb_refTabParamCount( pEnv->pRefTab, pEnv->szFuncKey );
      for( i = 0; i < n; i++ )
      {
         const HB_REFPARAM * pMine =
            hb_refTabParam( pEnv->pRefTab, pEnv->szFuncKey, i );
         if( ! pMine || ! pMine->szName || hb_stricmp( pMine->szName, szName ) != 0 )
            continue;
         /* a default of 0 or .F. is what C#'s zero gives anyway */
         if( pMine->fOmitted && ! pMine->fDeclDefault && ! pMine->fNilable &&
             ! pMine->fReassigned && ! pSlot->fZeroDefault &&
             hb_astIsValueSlot( pMine ) )
         {
            hb_snprintf( szDedup, sizeof( szDedup ), "W0043 %s %s %d",
                         szName, szKey, iPos );
            if( ! hb_astOrmSeen( iLine, szDedup ) )
               fprintf( stderr,
                        "hbtranspiler: %s(%d): warning W0043  "
                        "'%s' goes to '%s' (parameter %d), which declares a default, "
                        "but has none of its own and a caller leaves it out: C# "
                        "passes its zero where Harbour passed NIL and the default "
                        "applied; declare the same default here\n",
                        pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                        iLine, szName, szKey, iPos + 1 );
         }
         return;
      }
   }

   if( hb_astIsPolymorphicName( szName ) && pSlot->fConstDefault &&
       ! pSlot->fByRef )
   {
      for( i = iPos + 1, n = hb_refTabParamCount( pEnv->pRefTab, szKey ); i < n; i++ )
         if( hb_refTabIsRef( pEnv->pRefTab, szKey, i ) )
            return;   /* before a by-ref slot: nullable, NIL reaches it */
      hb_snprintf( szDedup, sizeof( szDedup ), "W0044 %s %s %d",
                   szName, szKey, iPos );
      if( ! hb_astOrmSeen( iLine, szDedup ) )
         fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0044  "
                  "'%s' may hold NIL and goes to '%s' (parameter %d), whose "
                  "declared default C# puts on the signature, where NIL cannot "
                  "reach it; pass the value meant\n",
                  pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                  iLine, szName, szKey, iPos + 1 );
   }
}

static void hb_astWidenArg( const char * szCallee, const char * szRow, int iPos,
                            PHB_EXPR pArg, HB_TYPEENV * pEnv, int iLine );

static void hb_astListEscape( PHB_EXPR pVal, int iLine, const char * szWhere );
static HB_BOOL hb_astListDynamic( const char * szType );
static void hb_astEscapeCheckExpr( const char * szDest, HB_BOOL fSlot, PHB_EXPR pExpr,
                                   HB_TYPEENV * pEnv, int iLine, const char * szWhere );

static void hb_astRefineArgList( const char * szCallee, PHB_EXPR pParms,
                                 HB_TYPEENV * pEnv, int iLine )
{
   PHB_EXPR pArg;
   int      iPos = 0;
   char     szStaticKey[ 256 ];
   char     szRowBuf[ 256 ];
   const char * szRow;
   const char * aszBind[ HB_AST_TYPEPARAMS ];

   if( ! szCallee || ! pEnv->pRefTab )
      return;

   /* STATIC functions are registered as `<FileBase>::<Name>` in the
      reftab to avoid colliding with free functions of the same name
      in other files. A bare-name call from within that file should
      refine the file-scoped entry; from outside, fall back to the
      bare-name (free) entry. Method-style keys (containing "::"
      already) skip this lookup. */
   if( pEnv->szFile && ! strstr( szCallee, "::" ) )
   {
      PHB_FNAME pSplit = hb_fsFNameSplit( pEnv->szFile );
      if( pSplit && pSplit->szName )
      {
         hb_snprintf( szStaticKey, sizeof( szStaticKey ), "%s::%s",
                      pSplit->szName, szCallee );
         /* > 0, not >= 0: a class named after its file (Queue in
            queue.prg) has member rows `Queue::Len` that collide
            case-insensitively with this `file::func` key, and the
            bare `len(::array)` builtin call would resolve to the
            MESSAGE alias's parameterless row (eight false W0018s).
            Member rows carry no parameters; requiring one keeps the
            static-key path to functions. */
         if( hb_refTabParamCount( pEnv->pRefTab, szStaticKey ) > 0 )
            szCallee = szStaticKey;
      }
      if( pSplit )
         hb_xfree( pSplit );
   }

   /* the slots this call leaves empty, a call with no arguments too */
   szRow = hb_astCallRowKey( szCallee, pEnv, szRowBuf, sizeof( szRowBuf ) );
   hb_astNoteOmitted( szRow, pParms, pEnv );

   /* W0049: a parameter that is a type parameter by itself (`xDefault AS
      T`) says what the call's result is, so the call passes it: left out
      or NIL, C# has no type for T and Harbour answers a NIL nothing
      expects. */
   {
      int nDecl = hb_refTabParamCount( pEnv->pRefTab, szCallee );
      int iSlot;
      for( iSlot = 0; iSlot < nDecl; iSlot++ )
      {
         const HB_REFPARAM * pP = hb_refTabParam( pEnv->pRefTab, szCallee, iSlot );
         PHB_EXPR pGiven = pParms;
         int i;
         if( ! pP || ! pP->fDeclType || ! hb_astIsTypeParam( pP->szType ) )
            continue;
         if( pGiven && ( pGiven->ExprType == HB_ET_LIST ||
                         pGiven->ExprType == HB_ET_ARGLIST ||
                         pGiven->ExprType == HB_ET_MACROARGLIST ) )
            pGiven = pGiven->value.asList.pExprList;
         for( i = 0; pGiven && i < iSlot; i++ )
            pGiven = pGiven->pNext;
         if( ! pGiven || pGiven->ExprType == HB_ET_NONE || pGiven->ExprType == HB_ET_NIL )
         {
            char szDedup[ 192 ];
            hb_snprintf( szDedup, sizeof( szDedup ), "W0049 %s:%d", szCallee, iSlot );
            if( ! hb_astOrmSeen( iLine, szDedup ) )
               fprintf( stderr,
                        "hbtranspiler: %s(%d): warning W0049  the call to '%s' "
                        "passes %s for '%s', which says what type it answers: "
                        "pass the default the caller wants (\"\", 0, 0.00, .F., "
                        "{})\n",
                        pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                        iLine, szCallee, pGiven && pGiven->ExprType == HB_ET_NIL ?
                        "NIL" : "nothing", pP->szName ? pP->szName : "?" );
         }
      }
   }
   if( ! pParms )
      return;

   hb_astCheckArity( szCallee, pParms, pEnv, iLine );

   /* a generic callee: what this call binds its type parameters to */
   hb_typeEnvCallBind( pEnv, szCallee, pParms, aszBind );

   if( pParms->ExprType == HB_ET_LIST ||
       pParms->ExprType == HB_ET_ARGLIST ||
       pParms->ExprType == HB_ET_MACROARGLIST )
      pArg = pParms->value.asList.pExprList;
   else
      pArg = pParms;

   while( pArg )
   {
      if( pArg->ExprType != HB_ET_NONE )
      {
         /* Unwrap `@var` at the call site so we infer from the
            referent, not the reference. */
         PHB_EXPR pEffective = pArg;
         if( pArg->ExprType == HB_ET_VARREF )
            pEffective = pArg;   /* keep as-is, asSymbol.name already works */
         else if( pArg->ExprType == HB_ET_REFERENCE )
            pEffective = pArg->value.asReference;

         /* By-ref marking. The scanner handles Self:method and free
            functions; here we cover the typed-receiver method calls
            (oCalc:Adjust(@n) and the like) where statically resolving
            the class needs the type env. */
         /* what it passes an `n` parameter (N-ARG, ORM-WIDEN) */
         hb_astWidenArg( szCallee, szRow, iPos, pArg, pEnv, iLine );
         if( pArg->ExprType == HB_ET_VARREF ||
             pArg->ExprType == HB_ET_REFERENCE )
            hb_refTabMark( pEnv->pRefTab, szCallee, iPos );
         /* W0024 for an argument, as for an assignment: an `i` parameter
            is long, and the call's (long) cast (hb_csEmitCallArgs) would
            drop a fraction the argument may hold. The row names the
            parameter; one the scan has not registered yet (a callee in a
            later file) is silent this pass and fires on the next. */
         else if( hb_astMayHoldFraction( pArg ) )
         {
            const HB_REFPARAM * pP =
               hb_refTabParam( pEnv->pRefTab, szCallee, iPos );
            if( pP && pP->szName && hb_astIsIntegerName( pP->szName ) )
            {
               char szDedup[ 192 ];
               hb_snprintf( szDedup, sizeof( szDedup ), "W0024 %s:%s",
                            szCallee, pP->szName );
               if( ! hb_astOrmSeen( iLine, szDedup ) )
                  fprintf( stderr,
                           "hbtranspiler: %s(%d): warning W0024  "
                           "passing a value that may hold a fraction as '%s' "
                           "to '%s' contradicts its Hungarian-prefix type "
                           "INTEGER\n",
                           pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
                           iLine, pP->szName, szCallee );
            }
         }

         {
            const char * szArgType =
               hb_astInferExprType( pEffective, pEnv );
            const HB_REFPARAM * pDecl =
               hb_refTabParam( pEnv->pRefTab, szCallee, iPos );
            const char * szAuditType;
            HB_REFINE_RESULT r;

            /* NARROW-ARG: a decimal given to a whole-number parameter, which
               the call casts to long. A value the scan proves whole is
               silent; the rest lose a fraction they may hold, without a
               word from C#. */
            if( pDecl && pDecl->szType && pDecl->szName && ! pDecl->fByRef &&
                hb_stricmp( pDecl->szType, "INTEGER" ) == 0 &&
                szArgType && hb_stricmp( szArgType, "NUMERIC" ) == 0 &&
                ! hb_astIsWholeByValue( pEffective, pEnv ) )
            {
               char szSym[ 192 ];
               hb_snprintf( szSym, sizeof( szSym ), "%s:%s", szCallee, pDecl->szName );
               if( ! hb_astOrmSeen( iLine, szSym ) )
                  hb_auditEmit( "NARROW-ARG", pEnv->szFile, iLine, szSym,
                                "a decimal passed to a whole-number parameter, cast (long)",
                                "make the value whole (an i name, Int()), or the parameter n" );
            }

            /* W0041: an argument for a declared parameter (`o AS CLASS X`).
               A generic parameter's ARRAY<T> is what this call binds T to,
               and an argument that would bind T otherwise, or a C# array,
               is no List<T> C# can take beside the others. */
            if( pDecl && pDecl->fDeclType )
            {
               char szWhat[ 192 ];
               char c = hb_astTypeParamOf( pDecl->szType );
               const char * szOwn = c && pEffective->ExprType != HB_ET_ARRAY ?
                                    hb_astTypeParamArg( szArgType ) : NULL;
               const char * szBound = c ? aszBind[ c - 'A' ] : NULL;
               if( c && hb_astIsFixedType( szArgType ) )
               {
                  char szMsg[ 256 ];
                  hb_snprintf( szMsg, sizeof( szMsg ),
                               "passing %s as '%s' to '%s', a List<%c>: a FIXED array "
                               "is a C# array, no List", szArgType,
                               pDecl->szName ? pDecl->szName : "?", szCallee, c );
                  hb_astDeclWarn( "W0041", pEnv->szFile, iLine, pDecl->szName, szMsg );
               }
               else if( szOwn && szBound && hb_stricmp( szOwn, szBound ) != 0 )
               {
                  char szMsg[ 256 ];
                  hb_snprintf( szMsg, sizeof( szMsg ),
                               "passing %s as '%s' to '%s', whose %c this call binds "
                               "to %s", szArgType, pDecl->szName ? pDecl->szName : "?",
                               szCallee, c, hb_stricmp( szBound, "USUAL" ) == 0 ?
                               "a plain array's elements" : szBound );
                  hb_astDeclWarn( "W0041", pEnv->szFile, iLine, pDecl->szName, szMsg );
               }
               /* a parameter that is T itself, with T bound to nothing (a
                  list literal as the default, an `x` value): any argument
                  is its T */
               else if( hb_astIsTypeParam( pDecl->szType ) &&
                        hb_stricmp( hb_astTypeParamSubst( pDecl->szType, aszBind ),
                                    "USUAL" ) == 0 )
                  ;
               else
               {
                  hb_snprintf( szWhat, sizeof( szWhat ), "passing %%s as '%s' to '%s'",
                               pDecl->szName ? pDecl->szName : "?", szCallee );
                  hb_astDeclCheckExpr( hb_astTypeParamSubst( pDecl->szType, aszBind ),
                                       pEffective, pEnv, pEnv->szFile, iLine,
                                       pDecl->szName, szWhat );
               }
            }
            /* W0041 for a plain array passed to a parameter other calls made
               a typed list, a FIXED array or a record (an undeclared `a`
               slot given one becomes one): C# takes no List<dynamic> there.
               hb_refTabRefineParamType keeps the slot, a plain array being
               its weak form while the scan converges, so the last pass,
               which decides W0041, sees only the ones that stay. */
            else if( pDecl && pDecl->szType && szArgType &&
                     hb_astIsArrayType( szArgType ) && ! hb_astIsTypedStorage( szArgType ) &&
                     ! hb_astTypeParamOf( szArgType ) &&
                     ( hb_astIsTypedStorage( pDecl->szType ) ||
                       hb_astIsRecordType( pEnv->pRefTab, pDecl->szType ) ) )
            {
               PHB_EXPR pLit = pEffective;
               while( ( pLit->ExprType == HB_ET_LIST || pLit->ExprType == HB_ET_ARGLIST ) &&
                      pLit->value.asList.pExprList && ! pLit->value.asList.pExprList->pNext )
                  pLit = pLit->value.asList.pExprList;
               /* a `{ … }` literal is emitted as the parameter's own list or
                  record (hb_csExpectLiteral): its elements are what must fit */
               if( pLit->ExprType == HB_ET_ARRAY )
               {
                  char szWhat[ 192 ];
                  hb_snprintf( szWhat, sizeof( szWhat ), "passing %%s as '%s' to '%s'",
                               pDecl->szName ? pDecl->szName : "?", szCallee );
                  hb_astDeclCheckExpr( pDecl->szType, pLit, pEnv, pEnv->szFile, iLine,
                                       pDecl->szName, szWhat );
               }
               else
               {
                  char szMsg[ 256 ];
                  hb_snprintf( szMsg, sizeof( szMsg ),
                               "passing %s as '%s' to '%s', which other calls made %s: "
                               "C# takes no plain array there",
                               szArgType, pDecl->szName ? pDecl->szName : "?", szCallee,
                               pDecl->szType );
                  hb_astDeclWarn( "W0041", pEnv->szFile, iLine, pDecl->szName, szMsg );
               }
            }
            /* W0041 for an untyped value passed to a parameter declared, or
               made by other calls, a typed list: C# converts it at run time
               and throws unless it holds one, and a plain array, which is
               what an untyped one nearly always is, is none (a report row
               reaching AAccess() through dynamic). A generic parameter,
               ARRAY<T>, binds T to it at run time instead. */
            if( pDecl && pDecl->szType && ! pDecl->fConflict &&
                hb_astIsTypedList( pDecl->szType ) &&
                pArg->ExprType != HB_ET_VARREF && pArg->ExprType != HB_ET_REFERENCE &&
                pEffective->ExprType != HB_ET_NIL && hb_astListDynamic( szArgType ) )
            {
               char szMsg[ 256 ];
               hb_snprintf( szMsg, sizeof( szMsg ),
                            "passing an untyped value as '%s' to '%s', an %s: C# converts "
                            "it at run time and throws unless it holds one",
                            pDecl->szName ? pDecl->szName : "?", szCallee, pDecl->szType );
               hb_astDeclWarn( "W0041", pEnv->szFile, iLine, pDecl->szName, szMsg );
            }
            /* an `a` variable, or any typed list, passed to a parameter C#
               holds as dynamic */
            if( pDecl && pArg->ExprType != HB_ET_VARREF && pArg->ExprType != HB_ET_REFERENCE )
            {
               char szWhere[ 160 ];
               hb_snprintf( szWhere, sizeof( szWhere ), "passed to %s() as %s", szCallee,
                            pDecl->szName ? pDecl->szName : "?" );
               if( hb_astListDynamic( pDecl->szType ) )
                  hb_astListEscape( pEffective, iLine, szWhere );
               /* a plain ARRAY slot is the weak form this call refines
                  (hb_refTabRefineParamType); one its callers left plain
                  reports them (W0041 above) */
               hb_astEscapeCheckExpr( pDecl->fConflict || ( pDecl->szType &&
                                         hb_stricmp( pDecl->szType, "ARRAY" ) == 0 ) ?
                                      NULL : pDecl->szType, HB_FALSE,
                                      pEffective, pEnv, iLine, szWhere );
            }
            /* an ARRAY<T> refines an undeclared slot as a plain ARRAY */
            {
               const char * szRefine = hb_astUndeclared( szArgType );
               if( szArgType && hb_stricmp( szArgType, "BLOCK" ) == 0 )
               {
                  const char * szSig = hb_astBlockExprSig( pEffective, pEnv );
                  if( szSig )
                     szRefine = szSig;
               }
               r = hb_refTabRefineParamType( pEnv->pRefTab, szCallee, iPos, szRefine );
            }

            /* ARG-DYNAMIC (audit only; Alex, 2026-09-29, plan C10): an
               untyped argument into a parameter its typed callers made a
               class. The parameter keeps the class, since an untyped
               caller has no say in it. In C# the call converts the value
               at run time and throws if it holds another class, where
               Harbour goes on while the object answers the messages sent
               to it. Listed for review, not gated: most are the right
               object reached untyped (a table out of hORMTables), and
               some rely on a guard the scan cannot see (`aBuffer[i]`
               after `aBuffer[i]:nType == ITEM`). A NIL passed is null
               in C#, which converts to any class. Two arguments C# binds
               statically are typed here though the inference leaves them
               OBJECT or untyped: `Self`, the class of the method
               it is in (SQLtTable passing itself to its helpers), and
               `@var`, the variable's type (a local declared `AS CLASS X`
               passed by reference). Only the audit reads them so: the
               inference is left as it is, so no parameter is refined. */
            szAuditType = szArgType;
            if( pEffective->ExprType == HB_ET_VARIABLE &&
                hb_stricmp( pEffective->value.asSymbol.name, "Self" ) == 0 &&
                pEnv->szSelfClass[ 0 ] )
               szAuditType = pEnv->szSelfClass;
            else if( pEffective->ExprType == HB_ET_VARREF &&
                     pEffective->value.asSymbol.name )
               szAuditType = hb_typeEnvGet( pEnv, pEffective->value.asSymbol.name );
            if( hb_auditActive() && pEffective->ExprType != HB_ET_NIL &&
                ( ! szAuditType || hb_stricmp( szAuditType, "USUAL" ) == 0 ||
                  hb_stricmp( szAuditType, "OBJECT" ) == 0 ) )
            {
               const HB_REFPARAM * pP =
                  hb_refTabParam( pEnv->pRefTab, szCallee, iPos );
               if( pP && pP->szType && ! pP->fConflict &&
                   ( hb_refTabIsClass( pEnv->pRefTab, pP->szType ) ||
                     hb_fieldTypesClassCanon( pP->szType ) ) )
               {
                  char szSym[ 192 ];
                  char szDetail[ 192 ];
                  hb_snprintf( szSym, sizeof( szSym ), "%s:%s", szCallee,
                               pP->szName ? pP->szName : "?" );
                  hb_snprintf( szDetail, sizeof( szDetail ),
                               "untyped argument into a %s parameter: "
                               "converted at run time, throws if it holds "
                               "another class", pP->szType );
                  hb_auditEmit( "ARG-DYNAMIC", pEnv->szFile, iLine, szSym,
                     szDetail,
                     "type the argument (an o<Class> name), or confirm a "
                     "guard makes its class certain" );
               }
            }

            /* ARG-DOWNCAST (audit only, as ARG-DYNAMIC): a parent passed
               to a parameter named or declared one of its subclasses.
               The call casts it in C# and throws there if it holds
               another subclass; a guard before the call (`nType ==
               ITEM`) is what makes it safe, and the scan cannot see it. */
            if( hb_auditActive() && szArgType )
            {
               const HB_REFPARAM * pP =
                  hb_refTabParam( pEnv->pRefTab, szCallee, iPos );
               if( pP && pP->szType && ! pP->fConflict && ! pP->fByRef &&
                   hb_astIsDowncast( pP->szType, szArgType ) )
               {
                  char szSym[ 192 ];
                  char szDetail[ 192 ];
                  hb_snprintf( szSym, sizeof( szSym ), "%s:%s", szCallee,
                               pP->szName ? pP->szName : "?" );
                  hb_snprintf( szDetail, sizeof( szDetail ),
                               "%s argument into a %s parameter: cast at the "
                               "call, throws if it holds another class",
                               szArgType, pP->szType );
                  hb_auditEmit( "ARG-DOWNCAST", pEnv->szFile, iLine, szSym,
                     szDetail,
                     "pass a view of the subclass, or confirm a guard makes "
                     "its class certain" );
               }
            }

            if( r == HB_REFINE_CONFLICT )
            {
               /* Emitted on the first call site that disagrees with
                  the slot's prior type. Subsequent ALREADY_CONFLICT
                  results stay silent — every non-USUAL caller against
                  an already-widened slot would otherwise re-warn
                  including the type that's actually "right", flooding
                  the gate with noise. scan.sh accumulates warnings
                  across passes so the pass-1 emission survives to
                  convergence.

                  Format matches W0020/W0021 etc. so scan.sh's
                  warning-capture grep picks it up. */
               const HB_REFPARAM * pP =
                  hb_refTabParam( pEnv->pRefTab, szCallee, iPos );
               const char * szPName = ( pP && pP->szName ) ? pP->szName : "?";
               const char * szF =
                  pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?";
               fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0022  "
                  "Call to '%s' passes %s for parameter '%s' but earlier "
                  "sites had a different type — downgrading to USUAL\n",
                  szF, iLine, szCallee,
                  szArgType ? szArgType : "?", szPName );
               {
                  char szSym[ 192 ];
                  hb_snprintf( szSym, sizeof( szSym ), "%s:%s",
                               szCallee, szPName );
                  hb_auditEmit( "W0022-USUAL", pEnv->szFile, iLine, szSym,
                     szArgType ? szArgType : "conflicting call-site types",
                     "reconcile call-site types or split the parameter" );
               }
            }
         }
      }
      hb_astCheckOmittedDefault( szRow, pArg, iPos, pEnv, iLine );
      pArg = pArg->pNext;
      iPos++;
   }
}

/* ---- ORM def-class contract checks (W0028..W0031) ----
   With --fieldtypes loaded, a def-class receiver's members are a
   closed, fully-typed contract, so violations can be surfaced at SCAN
   time (-GF: warnings.txt + --type-audit) instead of hours later as
   CS1061/CS0266/CS0037/CS0029 in the dotnet build. That keeps the
   scan phase alone viable as a CI contract-checker for the source
   branch. Non-halting; dedup'd across a file's scan+emit passes (same
   pattern as W0024), the table cleared per file (hb_astWarnScope). */
#define HB_ORM_DEDUP 4096
static struct { int iLine; char szKey[ 96 ]; } s_aOrmWarned[ HB_ORM_DEDUP ];
static int s_iOrmWarned = 0;

static HB_BOOL hb_astOrmSeen( int iLine, const char * szKey )
{
   int i;

   for( i = 0; i < s_iOrmWarned; i++ )
      if( s_aOrmWarned[ i ].iLine == iLine &&
          strcmp( s_aOrmWarned[ i ].szKey, szKey ) == 0 )
         return HB_TRUE;
   if( s_iOrmWarned < HB_ORM_DEDUP )
   {
      s_aOrmWarned[ s_iOrmWarned ].iLine = iLine;
      hb_strncpy( s_aOrmWarned[ s_iOrmWarned ].szKey, szKey,
                  sizeof( s_aOrmWarned[ 0 ].szKey ) - 1 );
      s_iOrmWarned++;
   }
   return HB_FALSE;
}

static char s_szWarnFile[ 512 ] = "";

void hb_astWarnScope( const char * szFile )
{
   if( szFile && strcmp( s_szWarnFile, szFile ) != 0 )
   {
      hb_strncpy( s_szWarnFile, szFile, sizeof( s_szWarnFile ) - 1 );
      s_iOrmWarned = 0;
   }
}

/* The def-class name when pRecv is a VARIABLE env-typed as a mapped
   ORM class, else NULL. Variable receivers only — same cheap, non-
   recursive rule as the inference hook. */
static const char * hb_astOrmRecvClass( PHB_EXPR pRecv, HB_TYPEENV * pEnv )
{
   const char * szT;

   if( ! pRecv || pRecv->ExprType != HB_ET_VARIABLE )
      return NULL;
   szT = hb_typeEnvGet( pEnv, pRecv->value.asSymbol.name );
   return ( szT && hb_fieldTypesClassCanon( szT ) ) ? szT : NULL;
}

/* W0028 — a member that is not in the def class's field set (or the
   OrmTable base surface), or one written with non-canonical casing.
   The former never persisted at runtime in Harbour either (the shHash
   only scatters/gathers contract fields) and is a CS1061 in C#; the
   latter runs fine in case-insensitive Harbour but not in C#. */
static void hb_astOrmMemberCheck( PHB_EXPR pSend, HB_TYPEENV * pEnv,
                                  int iLine )
{
   const char * szClass;
   const char * szMsg;
   const char * szCanon = NULL;

   if( ! pSend || pSend->ExprType != HB_ET_SEND ||
       ! pSend->value.asMessage.szMessage )
      return;
   szClass = hb_astOrmRecvClass( pSend->value.asMessage.pObject, pEnv );
   if( ! szClass )
      return;
   szMsg = pSend->value.asMessage.szMessage;

   if( hb_fieldTypesMember( szClass, szMsg, &szCanon ) ||
       hb_fieldTypesMember( "OrmTable", szMsg, &szCanon ) )
   {
      if( szCanon && strcmp( szCanon, szMsg ) != 0 &&
          ! hb_astOrmSeen( iLine, szMsg ) )
      {
         fprintf( stderr,
            "hbtranspiler: %s(%d): warning W0028  "
            "'%s:%s' — the def contract spells it '%s' "
            "(C# is case-sensitive)\n",
            pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?", iLine,
            szClass, szMsg, szCanon );
         hb_auditEmit( "ORM-MEMBER", pEnv->szFile, iLine, szMsg,
                       "case mismatch vs def contract", szCanon );
      }
   }
   else if( ! hb_astOrmSeen( iLine, szMsg ) )
   {
      fprintf( stderr,
         "hbtranspiler: %s(%d): warning W0028  "
         "'%s:%s' — no such field in the %s def contract "
         "(never persists at runtime; CS1061 in C#)\n",
         pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?", iLine,
         szClass, szMsg, szClass );
      hb_auditEmit( "ORM-MEMBER", pEnv->szFile, iLine, szMsg,
                    "member not in def contract", szClass );
   }
}

/* Typed-field write checks:
     W0029 — decimal-shaped RHS (or a /= ^= %= compound) into an
             int/long field: CS0266 at build, silent truncation risk
             in Harbour.
     W0030 — NIL into a value-typed field: CS0037; a DBF field can't
             hold NIL either.
     W0031 — cross-kind RHS (STRING into a numeric field, ...): CS0029;
             the same class of 9.0 bug W0024 catches for locals, but
             against the def contract instead of the Hungarian prefix. */
static void hb_astOrmAssignCheck( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                  int iLine )
{
   PHB_EXPR pLhs = pExpr->value.asOperator.pLeft;
   PHB_EXPR pRhs = pExpr->value.asOperator.pRight;
   const char * szClass;
   const char * szCs;
   const char * szRhsT;
   const char * szKind;
   char szSym[ 128 ];

   if( ! pLhs || pLhs->ExprType != HB_ET_SEND ||
       ! pLhs->value.asMessage.szMessage || ! pRhs )
      return;
   szClass = hb_astOrmRecvClass( pLhs->value.asMessage.pObject, pEnv );
   if( ! szClass )
   {
      /* not an ORM def class — a USER class member declared AS INTEGER
         (scan-registered `Class::member` rows) gets the same W0029
         narrowing check, mirroring the emitter's (long) coercion so
         suspicious decimal writers stay visible at scan. */
      PHB_EXPR pRecv = pLhs->value.asMessage.pObject;
      const char * szCls = NULL;
      if( pRecv && pRecv->ExprType == HB_ET_VARIABLE && pEnv->pRefTab )
      {
         if( hb_stricmp( pRecv->value.asSymbol.name, "Self" ) == 0 )
            szCls = pEnv->szSelfClass[ 0 ] ? pEnv->szSelfClass : NULL;
         else
         {
            const char * szT = hb_typeEnvGet( pEnv,
               pRecv->value.asSymbol.name );
            if( szT && hb_astIsClassType( szT ) &&
                ! hb_fieldTypesClassCanon( szT ) )
               szCls = szT;
         }
      }
      if( szCls )
      {
         int iDepth;
         for( iDepth = 0; szCls && iDepth < 16; iDepth++ )
         {
            const char * szMT = hb_refTabReturnType( pEnv->pRefTab,
               hb_refTabMethodKey( szCls,
                  pLhs->value.asMessage.szMessage ) );
            if( szMT )
            {
               if( hb_stricmp( szMT, "INTEGER" ) == 0 )
               {
                  const char * szRhsUT = hb_astInferExprType( pRhs, pEnv );
                  if( szRhsUT && strcmp( szRhsUT, "NUMERIC" ) == 0 &&
                      ! hb_astExprIsIntegral( pRhs, pEnv, NULL ) )
                  {
                     char szUSym[ 128 ];
                     hb_snprintf( szUSym, sizeof( szUSym ), "%s:%s",
                                  szCls, pLhs->value.asMessage.szMessage );
                     /* AUDIT-ONLY (was scan-warning W0029). A plain
                        decimal-into-AS-INTEGER-member write COMPILES —
                        the emitter inserts the (long) cast — so this
                        fails the "warning = definite fix, reaches zero"
                        rule (most are correct as-is; intended
                        truncations never clear). Demoted to the
                        ORM-NARROW audit for deliberate truncation
                        hunting; the compound /= %= ^= case below (a
                        real CS0266) stays a warning. */
                     if( ! hb_astOrmSeen( iLine, szUSym ) )
                        hb_auditEmit( "ORM-NARROW", pEnv->szFile, iLine,
                                      szUSym,
                                      "decimal RHS into AS INTEGER member",
                                      "long" );
                  }
               }
               break;
            }
            szCls = hb_refTabClassParent( pEnv->pRefTab, szCls );
         }
      }
      return;
   }
   szCs = hb_fieldTypesMember( szClass, pLhs->value.asMessage.szMessage,
                               NULL );
   /* a method, or a member declared with no TYPE (`dynamic`: SQLtTable's
      pDB, which a released table sets to NIL): nothing to check */
   if( ! szCs || strcmp( szCs, "method" ) == 0 ||
       strcmp( szCs, "dynamic" ) == 0 )
      return;
   hb_snprintf( szSym, sizeof( szSym ), "%s:%s", szClass,
                pLhs->value.asMessage.szMessage );

   if( pRhs->ExprType == HB_ET_NIL )
   {
      if( strcmp( szCs, "string" ) != 0 &&
          ! hb_astOrmSeen( iLine, szSym ) )
      {
         fprintf( stderr,
            "hbtranspiler: %s(%d): warning W0030  "
            "NIL assigned into value-typed field '%s' (%s) — "
            "a table field can't hold NIL (CS0037 in C#)\n",
            pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?", iLine, szSym, szCs );
         hb_auditEmit( "ORM-NIL", pEnv->szFile, iLine, szSym,
                       "NIL into value-typed field", szCs );
      }
      return;
   }

   /* /=, %=, ^= produce fractional/decimal results in Harbour no
      matter the operand types — always a narrowing write on an
      int/long field. */
   if( ( strcmp( szCs, "int" ) == 0 || strcmp( szCs, "long" ) == 0 ) &&
       ( pExpr->ExprType == HB_EO_DIVEQ ||
         pExpr->ExprType == HB_EO_MODEQ ||
         pExpr->ExprType == HB_EO_EXPEQ ) )
   {
      if( ! hb_astOrmSeen( iLine, szSym ) )
      {
         fprintf( stderr,
            "hbtranspiler: %s(%d): warning W0029  "
            "compound /=/%%=/^= on integer field '%s' — Harbour "
            "division is float; result won't fit the %s field "
            "(CS0266 in C#)\n",
            pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?", iLine, szSym, szCs );
         hb_auditEmit( "ORM-NARROW", pEnv->szFile, iLine, szSym,
                       "float compound-assign on int/long field", szCs );
      }
      return;
   }

   szRhsT = hb_astInferExprType( pRhs, pEnv );
   if( ! szRhsT || strcmp( szRhsT, "USUAL" ) == 0 ||
       strcmp( szRhsT, "OBJECT" ) == 0 )
      return;   /* unknown/dynamic RHS — nothing provable */

   if( ( strcmp( szCs, "int" ) == 0 || strcmp( szCs, "long" ) == 0 ) &&
       strcmp( szRhsT, "NUMERIC" ) == 0 &&
       /* a provably-integral RHS (int literal, INTEGER-typed var,
          int arithmetic, Len()-family returns) writes cleanly — only
          genuinely decimal-shaped values narrow */
       ! hb_astExprIsIntegral( pRhs, pEnv, NULL ) )
   {
      /* AUDIT-ONLY (was scan-warning W0029) — plain decimal-into-int-
         field write compiles via the emitter's (long) cast. Same
         demotion rationale as the AS INTEGER member case above. */
      if( ! hb_astOrmSeen( iLine, szSym ) )
         hb_auditEmit( "ORM-NARROW", pEnv->szFile, iLine, szSym,
                       "decimal-shaped RHS into int/long field", szCs );
      return;
   }

   szKind = NULL;
   if( strcmp( szCs, "int" ) == 0 || strcmp( szCs, "long" ) == 0 ||
       strcmp( szCs, "decimal" ) == 0 )
      szKind = "NUMERIC";
   else if( strcmp( szCs, "string" ) == 0 )
      szKind = "STRING";
   else if( strcmp( szCs, "bool" ) == 0 )
      szKind = "LOGICAL";
   else if( strcmp( szCs, "date" ) == 0 )
      szKind = "DATE";
   else if( strcmp( szCs, "timestamp" ) == 0 )
      szKind = "TIMESTAMP";

   if( szKind && strcmp( szRhsT, szKind ) != 0 &&
       ! ( strcmp( szKind, "NUMERIC" ) == 0 &&
           strcmp( szRhsT, "INTEGER" ) == 0 ) &&
       ! hb_astOrmSeen( iLine, szSym ) )
   {
      fprintf( stderr,
         "hbtranspiler: %s(%d): warning W0031  "
         "%s value written into '%s' — the def contract says %s "
         "(CS0029 in C#)\n",
         pEnv->szFile ? hb_strCollapsePath( pEnv->szFile ) : "?",
         iLine, szRhsT, szSym,
         szKind );
      hb_auditEmit( "ORM-TYPE", pEnv->szFile, iLine, szSym,
                    szRhsT, szKind );
   }
}

/* ---- MEMBER-TYPE evidence (audit-only recon) ----
   A user-class member meeting an ORM-typed field in an assignment or
   comparison ties that member to the field's exact C# type — the
   data-flow that lets POSStatus/Transaction/TranLine members be
   annotated AS INTEGER / AS LONG systematically instead of by name
   guessing (Transaction's nSale* members are renamed copies of ORM
   data no name-join can see). Emitted per site into --type-audit as
   MEMBER-TYPE rows; MEMBER-DIV rows record division involvement (the
   W0026-style disqualifier — an int-annotated member in `/` would
   truncate where Harbour gives a float). scripts/member-types.py
   aggregates sites into per-member proposals. */

/* SEND on an ORM def-class receiver -> the field's exact cs token. */
static const char * hb_astOrmFieldCs( PHB_EXPR pExpr, HB_TYPEENV * pEnv )
{
   const char * szClass;
   const char * szCs;

   if( ! pExpr || pExpr->ExprType != HB_ET_SEND ||
       ! pExpr->value.asMessage.szMessage )
      return NULL;
   szClass = hb_astOrmRecvClass( pExpr->value.asMessage.pObject, pEnv );
   if( ! szClass )
      return NULL;
   szCs = hb_fieldTypesMember( szClass, pExpr->value.asMessage.szMessage,
                               NULL );
   return ( szCs && strcmp( szCs, "method" ) != 0 &&
            strcmp( szCs, "dynamic" ) != 0 ) ? szCs : NULL;
}

/* A USER-class member send: Self:member (class from the enclosing
   method key) or var:member where the var's env type is a concrete
   class that is NOT an ORM def class. */
static HB_BOOL hb_astUserMemberSend( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                     const char ** pszOwner,
                                     const char ** pszMember )
{
   PHB_EXPR pRecv;

   if( ! pExpr || pExpr->ExprType != HB_ET_SEND ||
       ! pExpr->value.asMessage.szMessage )
      return HB_FALSE;
   pRecv = pExpr->value.asMessage.pObject;
   if( ! pRecv || pRecv->ExprType != HB_ET_VARIABLE )
      return HB_FALSE;

   if( hb_stricmp( pRecv->value.asSymbol.name, "Self" ) == 0 )
   {
      if( ! pEnv->szSelfClass[ 0 ] )
         return HB_FALSE;
      *pszOwner  = pEnv->szSelfClass;
      *pszMember = pExpr->value.asMessage.szMessage;
      return HB_TRUE;
   }

   {
      const char * szT = hb_typeEnvGet( pEnv, pRecv->value.asSymbol.name );
      if( szT && hb_astIsClassType( szT ) &&
          ! hb_fieldTypesClassCanon( szT ) )
      {
         *pszOwner  = szT;
         *pszMember = pExpr->value.asMessage.szMessage;
         return HB_TRUE;
      }
   }
   return HB_FALSE;
}

static void hb_astMemberTypeEvidence( PHB_EXPR pMember, const char * szCs,
                                      const char * szVia,
                                      HB_TYPEENV * pEnv, int iLine )
{
   const char * szOwner;
   const char * szMemberName;
   char szSym[ 160 ];
   char szDetail[ 96 ];

   if( ! hb_auditActive() || ! szCs )
      return;
   if( ! hb_astUserMemberSend( pMember, pEnv, &szOwner, &szMemberName ) )
      return;
   hb_snprintf( szSym, sizeof( szSym ), "%s::%s", szOwner, szMemberName );
   hb_snprintf( szDetail, sizeof( szDetail ), "%s via %s", szCs, szVia );
   hb_auditEmit( "MEMBER-TYPE", pEnv->szFile, iLine, szSym, szDetail,
                 szCs );
}

static void hb_astMemberDivEvidence( PHB_EXPR pMember, HB_TYPEENV * pEnv,
                                     int iLine, const char * szOp )
{
   const char * szOwner;
   const char * szMemberName;
   char szSym[ 160 ];

   if( ! hb_auditActive() )
      return;
   if( ! hb_astUserMemberSend( pMember, pEnv, &szOwner, &szMemberName ) )
      return;
   hb_snprintf( szSym, sizeof( szSym ), "%s::%s", szOwner, szMemberName );
   hb_auditEmit( "MEMBER-DIV", pEnv->szFile, iLine, szSym, szOp,
                 "fractional compound-assign writes into the member — "
                 "must stay NUMERIC" );
}

static void hb_astRefineExpr( PHB_EXPR pExpr, HB_TYPEENV * pEnv, int iLine );

/* ---- WHOLE-IN-DECIMAL (audit only) ----
   A def field declared with decimals (N 13,3) meeting a whole number:
   written from an INTEGER member, local or call, read into one, or
   returned by a routine declared AS INTEGER. The code says the value is
   whole and the def says the column holds fractions: each is a field to
   make N n,0 in a def migration, or a whole number that is wrong.
   ORM-NARROW sees the reads into members; nothing else sees the writes. A
   literal says nothing (every total is reset with 0), so the whole side
   is a value the scan types INTEGER: a variable, a member, a call, their
   arithmetic. */

/* pExpr, or with fInt the expression inside an Int() around it, as an ORM
   field the map has a row for: "Class:accessor", "DBNAME N len,dec", its
   decimals and its C# type. */
static HB_BOOL hb_astFieldRow( PHB_EXPR pExpr, HB_TYPEENV * pEnv, HB_BOOL fInt,
                               char * szSym, HB_SIZE nSym,
                               char * szShape, HB_SIZE nShape,
                               int * piDec, const char ** pszCs )
{
   const char * szClass;
   const char * szDb = NULL;
   int          iLen = 0;
   int          iDec = 0;
   int          iDepth;
   HB_BOOL      fFound = HB_FALSE;

   if( fInt && pExpr && pExpr->ExprType == HB_ET_FUNCALL &&
       pExpr->value.asFunCall.pFunName &&
       pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
       pExpr->value.asFunCall.pFunName->value.asSymbol.name &&
       hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "INT" ) == 0 )
   {
      PHB_EXPR pParms = pExpr->value.asFunCall.pParms;
      pExpr = pParms;
      if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                      pParms->ExprType == HB_ET_ARGLIST ) )
         pExpr = pParms->value.asList.pExprList;
   }
   if( ! pExpr || pExpr->ExprType != HB_ET_SEND ||
       ! pExpr->value.asMessage.szMessage )
      return HB_FALSE;
   szClass = hb_astOrmRecvClass( pExpr->value.asMessage.pObject, pEnv );
   for( iDepth = 0; szClass && iDepth < 8; iDepth++ )
   {
      if( hb_fieldTypesMemberShape( szClass, pExpr->value.asMessage.szMessage,
                                    &szDb, &iLen, &iDec ) )
      {
         fFound = HB_TRUE;
         break;
      }
      szClass = hb_fieldTypesClassParent( szClass );
   }
   if( ! fFound )
      return HB_FALSE;
   {
      const char * szCanon = hb_fieldTypesClassCanon( szClass );
      hb_snprintf( szSym, nSym, "%s:%s", szCanon ? szCanon : szClass,
                   pExpr->value.asMessage.szMessage );
   }
   hb_snprintf( szShape, nShape, "%s N %d,%d", szDb ? szDb : "?", iLen, iDec );
   if( piDec )
      *piDec = iDec;
   if( pszCs )
      *pszCs = hb_fieldTypesMember( szClass, pExpr->value.asMessage.szMessage, NULL );
   return HB_TRUE;
}

/* pExpr, or the expression inside an Int() around it, as an ORM field
   whose map row has decimals: "Class:accessor" and "DBNAME N len,dec". */
static HB_BOOL hb_astDecimalField( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                   char * szSym, HB_SIZE nSym,
                                   char * szShape, HB_SIZE nShape )
{
   int iDec = 0;

   return hb_astFieldRow( pExpr, pEnv, HB_TRUE, szSym, nSym, szShape, nShape,
                          &iDec, NULL ) && iDec > 0;
}

/* pExpr as an ORM field that holds a whole number: a numeric row with no
   decimals, long in C# (`oPLUTable:nNo`, PLUNO N 16,0). */
static HB_BOOL hb_astWholeField( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                 char * szSym, HB_SIZE nSym,
                                 char * szShape, HB_SIZE nShape )
{
   int          iDec = 0;
   const char * szCs = NULL;

   return hb_astFieldRow( pExpr, pEnv, HB_FALSE, szSym, nSym, szShape, nShape,
                          &iDec, &szCs ) && iDec == 0 && szCs &&
          ( strcmp( szCs, "long" ) == 0 || strcmp( szCs, "int" ) == 0 );
}

/* A whole number: what hb_astExprIsIntegral proves, a whole-number ORM
   field, and their sums, differences and products */
static HB_BOOL hb_astWholeValue( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                 const char * szSelf )
{
   char szSym[ 160 ];
   char szShape[ 64 ];

   if( ! pExpr )
      return HB_FALSE;
   if( hb_astWholeField( pExpr, pEnv, szSym, sizeof( szSym ),
                         szShape, sizeof( szShape ) ) )
      return HB_TRUE;
   switch( pExpr->ExprType )
   {
      case HB_EO_PLUS:
      case HB_EO_MINUS:
      case HB_EO_MULT:
         return hb_astWholeValue( pExpr->value.asOperator.pLeft, pEnv, szSelf ) &&
                hb_astWholeValue( pExpr->value.asOperator.pRight, pEnv, szSelf );
      case HB_EO_NEGATE:
         return hb_astWholeValue( pExpr->value.asOperator.pLeft, pEnv, szSelf );
      case HB_ET_LIST:   /* ( <expr> ) */
         if( pExpr->value.asList.pExprList &&
             ! pExpr->value.asList.pExprList->pNext )
            return hb_astWholeValue( pExpr->value.asList.pExprList, pEnv, szSelf );
         return HB_FALSE;
      default:
         break;
   }
   return hb_astExprIsIntegral( pExpr, pEnv, szSelf );
}

/* What a whole value is called in a row: a variable's name, `recv:member`
   down a chain (`oPOSStatus:oFree:iQty`), `Call()`, else "an INTEGER
   expression". */
static void hb_astWholeLabel( PHB_EXPR pExpr, char * szName, HB_SIZE nName )
{
   if( pExpr->ExprType == HB_ET_VARIABLE && pExpr->value.asSymbol.name )
      hb_strncpy( szName, pExpr->value.asSymbol.name, nName - 1 );
   else if( pExpr->ExprType == HB_ET_SEND && pExpr->value.asMessage.szMessage )
   {
      PHB_EXPR pRecv = pExpr->value.asMessage.pObject;
      char     szRecv[ 160 ];

      if( pRecv && ( pRecv->ExprType == HB_ET_VARIABLE || pRecv->ExprType == HB_ET_SEND ) )
         hb_astWholeLabel( pRecv, szRecv, sizeof( szRecv ) );
      else
         hb_strncpy( szRecv, "?", sizeof( szRecv ) - 1 );
      hb_snprintf( szName, nName, "%s:%s", szRecv, pExpr->value.asMessage.szMessage );
   }
   else if( pExpr->ExprType == HB_ET_FUNCALL && pExpr->value.asFunCall.pFunName &&
            pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
            pExpr->value.asFunCall.pFunName->value.asSymbol.name )
      hb_snprintf( szName, nName, "%s()",
                   pExpr->value.asFunCall.pFunName->value.asSymbol.name );
   else
      hb_strncpy( szName, "an INTEGER expression", nName - 1 );
}

/* A constant: a number, or a number negated */
static HB_BOOL hb_astNumericConstant( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return HB_FALSE;
   if( pExpr->ExprType == HB_ET_NUMERIC )
      return HB_TRUE;
   return pExpr->ExprType == HB_EO_NEGATE &&
          pExpr->value.asOperator.pLeft &&
          pExpr->value.asOperator.pLeft->ExprType == HB_ET_NUMERIC;
}

/* A value the scan types INTEGER that is not a constant */
static HB_BOOL hb_astWholeTyped( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                 char * szName, HB_SIZE nName )
{
   const char * szT;

   if( ! pExpr || hb_astNumericConstant( pExpr ) )
      return HB_FALSE;
   /* an `x` name holds anything on purpose, whatever it was last given */
   if( pExpr->ExprType == HB_ET_VARIABLE &&
       hb_astIsPolymorphicName( pExpr->value.asSymbol.name ) )
      return HB_FALSE;
   szT = hb_astInferExprType( pExpr, pEnv );
   if( ! szT || strcmp( szT, "INTEGER" ) != 0 )
      return HB_FALSE;
   hb_astWholeLabel( pExpr, szName, nName );
   return HB_TRUE;
}

/* Two sends of one member to one variable: `oT:nItems` and `oT:nItems` */
static HB_BOOL hb_astSameSend( PHB_EXPR pA, PHB_EXPR pB )
{
   PHB_EXPR pRa;
   PHB_EXPR pRb;

   if( ! pA || ! pB || pA->ExprType != HB_ET_SEND || pB->ExprType != HB_ET_SEND ||
       ! pA->value.asMessage.szMessage || ! pB->value.asMessage.szMessage ||
       hb_stricmp( pA->value.asMessage.szMessage, pB->value.asMessage.szMessage ) != 0 )
      return HB_FALSE;
   pRa = pA->value.asMessage.pObject;
   pRb = pB->value.asMessage.pObject;
   return pRa && pRb && pRa->ExprType == HB_ET_VARIABLE &&
          pRb->ExprType == HB_ET_VARIABLE &&
          pRa->value.asSymbol.name && pRb->value.asSymbol.name &&
          hb_stricmp( pRa->value.asSymbol.name, pRb->value.asSymbol.name ) == 0;
}

static void hb_astWholeDecimalEmit( HB_TYPEENV * pEnv, int iLine,
                                    const char * szSym, const char * szShape,
                                    const char * szHow, const char * szWhole )
{
   char szDetail[ 320 ];

   hb_snprintf( szDetail, sizeof( szDetail ), "%s %s %s", szShape, szHow, szWhole );
   hb_auditEmit( "WHOLE-IN-DECIMAL", pEnv->szFile, iLine, szSym, szDetail,
                 "the field N n,0 in plan E21's migration, or the whole number is wrong" );
}

/* `oT:nItems := iCount`, `oT:nItems += iCount`, `oT:nItems := oT:nItems +
   iCount`: the field written from a whole value; `iCount := oT:nItems`,
   `::iX := Int( oT:nItems )`: a whole target read from the field. */
static void hb_astWholeDecimalAssign( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                      int iLine )
{
   PHB_EXPR pLhs = pExpr->value.asOperator.pLeft;
   PHB_EXPR pRhs = pExpr->value.asOperator.pRight;
   char     szSym[ 160 ];
   char     szShape[ 64 ];
   char     szWhole[ 160 ];

   if( ! hb_auditActive() || ! pLhs || ! pRhs ||
       ( pExpr->ExprType != HB_EO_ASSIGN && pExpr->ExprType != HB_EO_PLUSEQ &&
         pExpr->ExprType != HB_EO_MINUSEQ ) )
      return;

   if( pLhs->ExprType == HB_ET_SEND &&
       hb_astDecimalField( pLhs, pEnv, szSym, sizeof( szSym ), szShape, sizeof( szShape ) ) )
   {
      PHB_EXPR pWhole = pRhs;
      if( pExpr->ExprType == HB_EO_ASSIGN &&
          ( pRhs->ExprType == HB_EO_PLUS || pRhs->ExprType == HB_EO_MINUS ) )
      {
         if( hb_astSameSend( pRhs->value.asOperator.pLeft, pLhs ) )
            pWhole = pRhs->value.asOperator.pRight;
         else if( pRhs->ExprType == HB_EO_PLUS &&
                  hb_astSameSend( pRhs->value.asOperator.pRight, pLhs ) )
            pWhole = pRhs->value.asOperator.pLeft;
      }
      if( hb_astWholeTyped( pWhole, pEnv, szWhole, sizeof( szWhole ) ) )
         hb_astWholeDecimalEmit( pEnv, iLine, szSym, szShape, "written from", szWhole );
      return;
   }

   if( hb_astDecimalField( pRhs, pEnv, szSym, sizeof( szSym ), szShape, sizeof( szShape ) ) )
   {
      const char * szT = NULL;
      if( pLhs->ExprType == HB_ET_VARIABLE && pLhs->value.asSymbol.name &&
          ! hb_astIsPolymorphicName( pLhs->value.asSymbol.name ) )
         szT = hb_typeEnvGet( pEnv, pLhs->value.asSymbol.name );
      else if( pLhs->ExprType == HB_ET_SEND )
         szT = hb_astInferExprType( pLhs, pEnv );
      if( szT && strcmp( szT, "INTEGER" ) == 0 )
      {
         hb_astWholeLabel( pLhs, szWhole, sizeof( szWhole ) );
         hb_astWholeDecimalEmit( pEnv, iLine, szSym, szShape, "read into", szWhole );
      }
   }
}

/* `LOCAL iCount := oT:nItems`: a whole local initialised from the field */
static void hb_astWholeDecimalInit( const char * szVar, PHB_EXPR pInit,
                                    HB_TYPEENV * pEnv, int iLine )
{
   const char * szT;
   char         szSym[ 160 ];
   char         szShape[ 64 ];

   if( ! hb_auditActive() || ! szVar || ! pInit || hb_astIsPolymorphicName( szVar ) )
      return;
   szT = hb_typeEnvGet( pEnv, szVar );
   if( szT && strcmp( szT, "INTEGER" ) == 0 &&
       hb_astDecimalField( pInit, pEnv, szSym, sizeof( szSym ), szShape, sizeof( szShape ) ) )
      hb_astWholeDecimalEmit( pEnv, iLine, szSym, szShape, "read into", szVar );
}

/* `RETURN oT:nItems` in a routine declared AS INTEGER */
static void hb_astWholeDecimalReturn( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                      int iLine )
{
   char szSym[ 160 ];
   char szShape[ 64 ];
   char szWhole[ 300 ];

   if( ! hb_auditActive() || ! pExpr || ! pEnv->szDeclRet ||
       hb_stricmp( pEnv->szDeclRet, "INTEGER" ) != 0 )
      return;
   if( hb_astDecimalField( pExpr, pEnv, szSym, sizeof( szSym ), szShape, sizeof( szShape ) ) )
   {
      hb_snprintf( szWhole, sizeof( szWhole ), "%s() AS INTEGER",
                   pEnv->szFuncKey[ 0 ] ? pEnv->szFuncKey : "?" );
      hb_astWholeDecimalEmit( pEnv, iLine, szSym, szShape, "returned by", szWhole );
   }
}

/* A numeric literal, or its negation, with a fraction: 0.5, not 0.00 */
static HB_BOOL hb_astConstantHasFraction( PHB_EXPR pExpr )
{
   if( pExpr->ExprType == HB_EO_NEGATE )
      pExpr = pExpr->value.asOperator.pLeft;
   return pExpr && pExpr->ExprType == HB_ET_NUMERIC &&
          pExpr->value.asNum.NumType != HB_ET_LONG &&
          pExpr->value.asNum.val.d != ( double ) ( HB_MAXINT ) pExpr->value.asNum.val.d;
}

/* What a value written into a number is */
#define HB_WV_WHOLE     1   /* a whole number the scan proves, not a literal */
#define HB_WV_LITERAL   2   /* a literal with no fraction */
#define HB_WV_FRACTION  3   /* may hold a fraction: a division, a power, a
                               literal with one, a field with decimals */
#define HB_WV_UNPROVEN  4   /* a number the scan cannot prove either way */

static int hb_astWholeKind( PHB_EXPR pValue, HB_TYPEENV * pEnv, const char * szSelf )
{
   char         szSym[ 160 ];
   char         szShape[ 64 ];
   const char * szT;
   int          iDec = 0;

   if( ! pValue )
      return HB_WV_UNPROVEN;
   if( hb_astNumericConstant( pValue ) )
      return hb_astConstantHasFraction( pValue ) ? HB_WV_FRACTION : HB_WV_LITERAL;
   if( hb_astMayHoldFraction( pValue ) ||
       ( hb_astFieldRow( pValue, pEnv, HB_FALSE, szSym, sizeof( szSym ),
                         szShape, sizeof( szShape ), &iDec, NULL ) && iDec > 0 ) )
      return HB_WV_FRACTION;
   if( hb_astWholeValue( pValue, pEnv, szSelf ) )
      return HB_WV_WHOLE;
   szT = hb_astInferExprType( pValue, pEnv );
   return szT && strcmp( szT, "INTEGER" ) == 0 ? HB_WV_WHOLE : HB_WV_UNPROVEN;
}

/* What a value is called in a row */
static void hb_astValueLabel( PHB_EXPR pValue, char * szBuf, HB_SIZE nBuf )
{
   if( pValue && ( pValue->ExprType == HB_ET_VARIABLE || pValue->ExprType == HB_ET_SEND ||
                   pValue->ExprType == HB_ET_FUNCALL ) )
      hb_astWholeLabel( pValue, szBuf, nBuf );
   else
      hb_strncpy( szBuf, pValue && hb_astNumericConstant( pValue ) ? "a literal" : "an expression",
                  nBuf - 1 );
}

/* ---- What each `n` variable of a routine is given (audit only) ----
   Pass 5 (hb_astRefineBlock()) notes every write to an `n` variable, and
   hb_astWidenEmit() turns them into rows once the routine is walked. It
   runs after Pass 2.5, so a local Pass 2.5 made long reads INTEGER and
   stays out. The rows are rename_locals.py's worklist.
     ORM-WIDEN        ORM-NARROW's mirror: a whole-number ORM field
                      (`oPLUTable:nNo`, long in C#) read into an `n` local
                      given only whole numbers, or passed to an `n`
                      parameter typed NUMERIC
     WHOLE-N          an `n` local every write to which is a whole number,
                      never passed by @, a FOR EACH or a RECOVER USING
                      variable: an `i` name, safely
     WHOLE-N-BLOCKED  an `n` local given a whole number the scan proves and
                      no fraction, but one value it cannot prove: the first
                      such write, the source fix to make
     N-LOCAL, N-PARAM rows audit.py takes out of the leaderboard: what
     N-ARG, N-DYNSEND every `n` local is given (notes/n-locals.tsv), what
                      each `n` parameter's body writes into it, what each
                      call passes it, and the sends through an untyped
                      receiver, whose method no row can name; it joins the
                      last three into notes/whole-params.tsv */
#define HB_WIDEN_MAX 256
static struct
{
   const char * szName;
   int          iField;          /* its first read of a whole field, 0 for none */
   char         szSym[ 160 ];
   char         szShape[ 64 ];
   HB_BOOL      fWhole;          /* a whole number the scan proves, not a literal */
   HB_BOOL      fFraction;       /* a value that may hold a fraction */
   int          iBlock;          /* the first value it cannot prove, 0 for none */
   char         szBlock[ 160 ];  /* and what that value is */
} s_aWiden[ HB_WIDEN_MAX ];
static int s_iWiden = 0;

/* The entry of an `n` variable, -1 for any other name */
static int hb_astWidenSlot( const char * szName )
{
   const char * szPrefix;
   int          i;

   if( ! szName )
      return -1;
   szPrefix = hb_astInferFromPrefix( szName );
   if( ! szPrefix || strcmp( szPrefix, "NUMERIC" ) != 0 )
      return -1;
   for( i = 0; i < s_iWiden; i++ )
      if( hb_stricmp( s_aWiden[ i ].szName, szName ) == 0 )
         return i;
   if( s_iWiden >= HB_WIDEN_MAX )
      return -1;
   memset( &s_aWiden[ s_iWiden ], 0, sizeof( s_aWiden[ 0 ] ) );
   s_aWiden[ s_iWiden ].szName = szName;
   return s_iWiden++;
}

static void hb_astWidenNote( int i, int iKind, int iLine, const char * szWhat )
{
   if( iKind == HB_WV_WHOLE )
      s_aWiden[ i ].fWhole = HB_TRUE;
   else if( iKind == HB_WV_FRACTION )
      s_aWiden[ i ].fFraction = HB_TRUE;
   else if( iKind == HB_WV_UNPROVEN && ! s_aWiden[ i ].iBlock )
   {
      s_aWiden[ i ].iBlock = iLine;
      hb_strncpy( s_aWiden[ i ].szBlock, szWhat, sizeof( s_aWiden[ i ].szBlock ) - 1 );
   }
}

/* A write to a variable: `:=`, an initialiser, a FOR's start or a DEFAULT
   (iOp HB_EO_ASSIGN), or a compound assignment */
static void hb_astWidenWrite( const char * szName, PHB_EXPR pValue, int iOp,
                              HB_TYPEENV * pEnv, int iLine )
{
   char szSym[ 160 ];
   char szShape[ 64 ];
   char szWhat[ 160 ];
   int  i;

   if( ! hb_auditActive() || ( i = hb_astWidenSlot( szName ) ) < 0 )
      return;
   if( iOp == HB_EO_DIVEQ || iOp == HB_EO_EXPEQ )
   {
      s_aWiden[ i ].fFraction = HB_TRUE;
      return;
   }
   if( iOp == HB_EO_ASSIGN && ! s_aWiden[ i ].iField &&
       hb_astWholeField( pValue, pEnv, szSym, sizeof( szSym ),
                         szShape, sizeof( szShape ) ) )
   {
      s_aWiden[ i ].iField = iLine;
      hb_strncpy( s_aWiden[ i ].szSym, szSym, sizeof( s_aWiden[ i ].szSym ) - 1 );
      hb_strncpy( s_aWiden[ i ].szShape, szShape, sizeof( s_aWiden[ i ].szShape ) - 1 );
   }
   hb_astValueLabel( pValue, szWhat, sizeof( szWhat ) );
   hb_astWidenNote( i, hb_astWholeKind( pValue, pEnv, szName ), iLine, szWhat );
}

/* A variable that may be given anything; szWhat says how */
static void hb_astWidenOther( const char * szName, int iLine, const char * szWhat )
{
   int i;

   if( hb_auditActive() && ( i = hb_astWidenSlot( szName ) ) >= 0 )
      hb_astWidenNote( i, HB_WV_UNPROVEN, iLine, szWhat );
}

/* A LOCAL or STATIC of the routine with no declared type, and its line */
static HB_BOOL hb_astWidenLocal( PHB_AST_NODE pBody, const char * szName, int * piLine )
{
   PHB_AST_NODE pDecl;

   for( pDecl = pBody->value.asBlock.pFirst; pDecl; pDecl = pDecl->pNext )
      if( ( pDecl->type == HB_AST_LOCAL || pDecl->type == HB_AST_STATIC ) &&
          pDecl->value.asVar.szName &&
          hb_stricmp( pDecl->value.asVar.szName, szName ) == 0 )
      {
         *piLine = pDecl->iLine;
         return ! pDecl->value.asVar.szDeclType;
      }
   return HB_FALSE;
}

/* The routine's rows, once it is walked: its own LOCALs and STATICs, as
   rename_locals.py renames within a routine, and an N-PARAM row for each
   `n` parameter */
static void hb_astWidenEmit( PHB_AST_NODE pFunc, PHB_AST_NODE pBody, HB_TYPEENV * pEnv )
{
   int i;
   int iPos;
   int nParams;

   if( ! hb_auditActive() || ! pBody )
      return;
   /* no routine key: the file's STATICs, which other routines write */
   for( i = 0; pEnv->szFuncKey[ 0 ] && i < s_iWiden; i++ )
   {
      const char * szName = s_aWiden[ i ].szName;
      const char * szT = hb_typeEnvGet( pEnv, szName );
      char         szSym[ 320 ];
      char         szDetail[ 400 ];
      int          iDecl = 0;

      /* WHOLE-N-TYPED: an `n` local the scan has made a whole number
         already, a long in C#. Its type is right and its name is not; the
         rows below list only the `n` locals C# keeps decimal, so these
         were on no list. */
      if( szT && strcmp( szT, "INTEGER" ) == 0 &&
          hb_astWidenLocal( pBody, szName, &iDecl ) )
      {
         const char * szPrefix = hb_astInferType( szName, NULL );
         if( szPrefix && strcmp( szPrefix, "NUMERIC" ) == 0 )
         {
            hb_snprintf( szSym, sizeof( szSym ), "%s:%s", pEnv->szFuncKey, szName );
            hb_snprintf( szDetail, sizeof( szDetail ),
                         "%s is a whole number already, a long in C#, and named a decimal", szName );
            hb_auditEmit( "WHOLE-N-TYPED", pEnv->szFile, iDecl, szSym, szDetail,
                          "an i name (rename_locals.py)" );
         }
         continue;
      }
      if( ! szT || strcmp( szT, "NUMERIC" ) != 0 ||
          ! hb_astWidenLocal( pBody, szName, &iDecl ) )
         continue;
      hb_snprintf( szSym, sizeof( szSym ), "%s:%s", pEnv->szFuncKey, szName );
      /* N-LOCAL: every `n` local, and what it is given */
      if( s_aWiden[ i ].fFraction )
         hb_strncpy( szDetail, "fraction", sizeof( szDetail ) - 1 );
      else if( s_aWiden[ i ].iBlock )
         hb_snprintf( szDetail, sizeof( szDetail ), "unproven; line %d: %s",
                      s_aWiden[ i ].iBlock, s_aWiden[ i ].szBlock );
      else
         hb_strncpy( szDetail, "whole", sizeof( szDetail ) - 1 );
      hb_auditCensus( "N-LOCAL", pEnv->szFile, iDecl, szSym, szDetail );
      if( s_aWiden[ i ].fFraction )
         continue;
      if( s_aWiden[ i ].iBlock == 0 && s_aWiden[ i ].iField )
      {
         hb_snprintf( szDetail, sizeof( szDetail ), "%s read into %s",
                      s_aWiden[ i ].szShape, szName );
         hb_auditEmit( "ORM-WIDEN", pEnv->szFile, s_aWiden[ i ].iField,
                       s_aWiden[ i ].szSym, szDetail,
                       "an i name (rename_locals.py)" );
      }
      else if( s_aWiden[ i ].iBlock == 0 )
      {
         hb_snprintf( szDetail, sizeof( szDetail ),
                      "every write to %s is a whole number", szName );
         hb_auditEmit( "WHOLE-N", pEnv->szFile, iDecl, szSym, szDetail,
                       "an i name (rename_locals.py)" );
      }
      else if( s_aWiden[ i ].fWhole )
      {
         hb_snprintf( szDetail, sizeof( szDetail ),
                      "%s is given a whole number, and at line %d %s",
                      szName, s_aWiden[ i ].iBlock, s_aWiden[ i ].szBlock );
         hb_auditEmit( "WHOLE-N-BLOCKED", pEnv->szFile, s_aWiden[ i ].iBlock,
                       szSym, szDetail,
                       "make that value whole (AS INTEGER, IntVal(), an i name)" );
      }
   }

   /* what the body writes into each `n` parameter: the routine's reftab
      row names them (its variable list holds its locals too) */
   if( ! pFunc || ! pEnv->szFuncKey[ 0 ] || ! pEnv->pRefTab )
      return;
   nParams = hb_refTabParamCount( pEnv->pRefTab, pEnv->szFuncKey );
   for( iPos = 0; iPos < nParams; iPos++ )
   {
      const HB_REFPARAM * pParam = hb_refTabParam( pEnv->pRefTab, pEnv->szFuncKey, iPos );
      const char * szPrefix = pParam && pParam->szName ?
                              hb_astInferFromPrefix( pParam->szName ) : NULL;
      const char * szT;
      char         szSym[ 320 ];
      char         szDetail[ 320 ];

      if( ! szPrefix || strcmp( szPrefix, "NUMERIC" ) != 0 )
         continue;
      szT = hb_typeEnvGet( pEnv, pParam->szName );
      if( szT && strcmp( szT, "NUMERIC" ) != 0 )
         continue;
      for( i = 0; i < s_iWiden; i++ )
         if( hb_stricmp( s_aWiden[ i ].szName, pParam->szName ) == 0 )
            break;
      hb_snprintf( szSym, sizeof( szSym ), "%s:%d:%s",
                   pEnv->szFuncKey, iPos, pParam->szName );
      if( i < s_iWiden && s_aWiden[ i ].fFraction )
         hb_strncpy( szDetail, "fraction", sizeof( szDetail ) - 1 );
      else if( i < s_iWiden && s_aWiden[ i ].iBlock )
         hb_snprintf( szDetail, sizeof( szDetail ), "unproven; line %d: %s",
                      s_aWiden[ i ].iBlock, s_aWiden[ i ].szBlock );
      else
         hb_strncpy( szDetail, "whole", sizeof( szDetail ) - 1 );
      hb_auditCensus( "N-PARAM", pEnv->szFile, pFunc->iLine, szSym, szDetail );
   }
}

/* What a call passes an `n` parameter (N-ARG), and ORM-WIDEN for a
   whole-number field passed to one typed NUMERIC. szRow is the row the
   call reaches (a method a parent defines), szCallee what it names. */
static void hb_astWidenArg( const char * szCallee, const char * szRow, int iPos,
                            PHB_EXPR pArg, HB_TYPEENV * pEnv, int iLine )
{
   char                szSym[ 160 ];
   char                szShape[ 64 ];
   char                szWhat[ 160 ];
   char                szCensus[ 320 ];
   const char *        szKey = szRow ? szRow : szCallee;
   const char *        szKind;
   const HB_REFPARAM * pP;
   const char *        szPrefix;

   if( ! hb_auditActive() || ! pEnv->pRefTab || ! szKey || ! pArg )
      return;
   pP = hb_refTabParam( pEnv->pRefTab, szKey, iPos );
   if( ! pP || ! pP->szName )
      return;
   szPrefix = hb_astInferFromPrefix( pP->szName );
   if( ! szPrefix || strcmp( szPrefix, "NUMERIC" ) != 0 )
      return;

   if( pArg->ExprType == HB_ET_VARREF || pArg->ExprType == HB_ET_REFERENCE )
   {
      szKind = "byref";
      hb_strncpy( szWhat, "@", sizeof( szWhat ) - 1 );
   }
   else
   {
      int iKind = hb_astWholeKind( pArg, pEnv, NULL );
      szKind = iKind == HB_WV_WHOLE || iKind == HB_WV_LITERAL ? "whole"
             : iKind == HB_WV_FRACTION ? "fraction" : "unproven";
      hb_astValueLabel( pArg, szWhat, sizeof( szWhat ) );
   }
   hb_snprintf( szCensus, sizeof( szCensus ), "%s:%d:%s:%s",
                szKey, iPos, pP->szName, szKind );
   hb_auditCensus( "N-ARG", pEnv->szFile, iLine, szCensus, szWhat );

   if( ! pP->fConflict && pP->szType && strcmp( pP->szType, "NUMERIC" ) == 0 &&
       hb_astWholeField( pArg, pEnv, szSym, sizeof( szSym ),
                         szShape, sizeof( szShape ) ) )
   {
      char szParam[ 192 ];
      char szDetail[ 320 ];
      hb_snprintf( szParam, sizeof( szParam ), "%s:%s", szKey, pP->szName );
      hb_snprintf( szDetail, sizeof( szDetail ), "%s (%s) passed to %s",
                   szShape, szSym, pP->szName );
      hb_auditEmit( "ORM-WIDEN", pEnv->szFile, iLine, szParam, szDetail,
                    "an i parameter, with its callers' locals" );
   }
}

/* ---- What each undeclared `a` variable of a routine holds (audit only) ----
   Plan C12: an array that only ever holds strings, or objects of one class,
   can be declared so, a typed list. Pass 5 notes what is put into each `a`
   LOCAL or STATIC with no declaration: an element (`a[ i ] := x`, AAdd(),
   hb_AIns(), AFill(), a literal's), or the whole array (`a := …`), which
   says something only when it is a literal or the scan knows its element
   type. `{}`, NIL and ASize()'s padding say nothing (NIL is null in a list
   of strings or of a class); Array( n ) and `LOCAL a[ n ]` block, as they
   make a List<dynamic>, and so does an array passed by @, a FOR EACH or a
   RECOVER USING variable. Each value is of one kind: strings, whole
   numbers (INTEGER, a literal with no fraction: long in C#), numbers
   (NUMERIC, a decimal; with whole numbers, numbers), arrays, hashes,
   logicals, dates, a class (with its subclasses, the ancestor), a record,
   or another type. hb_astListEmit() writes, once the routine is walked:
     LIST-STRING   every element put into it is a string: AS ARRAY OF
                   CHARACTER
     LIST-CLASS    every element an object of one class, or of its
                   subclasses: AS ARRAY OF CLASS X
     LIST-INTEGER  every element a whole number: AS ARRAY OF INTEGER
     LIST-BLOCKED  one of those kinds, and one value the scan cannot
                   prove: the first, the source fix to make
     LIST-ESCAPES  strings or whole numbers, and the variable itself put
                   where C# holds it as dynamic (hb_astListEscape()): the
                   first such place, what to type first
     A-LOCAL       (census) every `a` LOCAL with what it holds, one kind,
                   mixed (two or more), escaping or unproven; audit.py
                   moves the rows to notes/a-locals.tsv */
#define HB_LK_STRING   1
#define HB_LK_WHOLE    2
#define HB_LK_NUMBER   3
#define HB_LK_ARRAY    4
#define HB_LK_HASH     5
#define HB_LK_LOGICAL  6
#define HB_LK_DATE     7
#define HB_LK_CLASS    8
#define HB_LK_RECORD   9
#define HB_LK_OTHER   10

static struct
{
   const char * szName;
   int          iKind;           /* the kind of what is put in, 0 for nothing yet */
   const char * szType;          /* a class's, a record's or another type's name */
   int          iMixed;          /* where a second kind came, 0 for none */
   char         szMixed[ 160 ];  /* and the two */
   int          iBlock;          /* the first value the scan cannot prove, 0 for none */
   char         szBlock[ 160 ];  /* and what that value is */
   int          iEscape;         /* where it is first put where C# holds it as dynamic */
   char         szEscape[ 160 ]; /* and where that is */
} s_aList[ HB_WIDEN_MAX ];
static int s_iList = 0;

/* The entry of an `a` variable, -1 for any other name */
static int hb_astListSlot( const char * szName )
{
   const char * szPrefix;
   int          i;

   if( ! szName || ! hb_auditActive() )
      return -1;
   szPrefix = hb_astInferFromPrefix( szName );
   if( ! szPrefix || strcmp( szPrefix, "ARRAY" ) != 0 )
      return -1;
   for( i = 0; i < s_iList; i++ )
      if( hb_stricmp( s_aList[ i ].szName, szName ) == 0 )
         return i;
   if( s_iList >= HB_WIDEN_MAX )
      return -1;
   memset( &s_aList[ s_iList ], 0, sizeof( s_aList[ 0 ] ) );
   s_aList[ s_iList ].szName = szName;
   return s_iList++;
}

static void hb_astListBlock( int i, int iLine, const char * szWhat )
{
   if( ! s_aList[ i ].iBlock )
   {
      s_aList[ i ].iBlock = iLine;
      hb_strncpy( s_aList[ i ].szBlock, szWhat, sizeof( s_aList[ i ].szBlock ) - 1 );
   }
}

/* What a kind is called in a row */
static void hb_astListKindName( int iKind, const char * szType, char * szBuf, HB_SIZE nBuf )
{
   switch( iKind )
   {
      case HB_LK_STRING:  hb_strncpy( szBuf, "strings", nBuf - 1 ); break;
      case HB_LK_WHOLE:   hb_strncpy( szBuf, "whole numbers", nBuf - 1 ); break;
      case HB_LK_NUMBER:  hb_strncpy( szBuf, "numbers", nBuf - 1 ); break;
      case HB_LK_ARRAY:   hb_strncpy( szBuf, "arrays", nBuf - 1 ); break;
      case HB_LK_HASH:    hb_strncpy( szBuf, "hashes", nBuf - 1 ); break;
      case HB_LK_LOGICAL: hb_strncpy( szBuf, "logicals", nBuf - 1 ); break;
      case HB_LK_DATE:    hb_strncpy( szBuf, "dates", nBuf - 1 ); break;
      case HB_LK_CLASS:   hb_snprintf( szBuf, nBuf, "class %s", szType ); break;
      case HB_LK_RECORD:  hb_snprintf( szBuf, nBuf, "record %s", szType ); break;
      default:            hb_snprintf( szBuf, nBuf, "%s values", szType ? szType : "?" ); break;
   }
}

/* A value of kind iKind (szType its class, record or type) put into entry i */
static void hb_astListAdd( int i, int iKind, const char * szType, HB_TYPEENV * pEnv, int iLine )
{
   int          iCur = s_aList[ i ].iKind;
   const char * szCur = s_aList[ i ].szType;

   if( ! iCur )
   {
      s_aList[ i ].iKind = iKind;
      s_aList[ i ].szType = szType;
      return;
   }
   if( iCur == iKind && iKind == HB_LK_CLASS && hb_stricmp( szCur, szType ) != 0 )
   {
      /* a class and its subclasses: the ancestor */
      HB_BOOL fClasses = pEnv->pRefTab && hb_refTabIsClass( pEnv->pRefTab, szCur ) &&
                         hb_refTabIsClass( pEnv->pRefTab, szType );
      if( fClasses && hb_refTabIsKindOf( pEnv->pRefTab, szCur, szType ) )
      {
         s_aList[ i ].szType = szType;
         return;
      }
      if( fClasses && hb_refTabIsKindOf( pEnv->pRefTab, szType, szCur ) )
         return;
   }
   else if( iCur == iKind && ( ( iKind != HB_LK_RECORD && iKind != HB_LK_OTHER ) ||
                               hb_stricmp( szCur, szType ) == 0 ) )
      return;
   /* a whole number and a decimal: numbers */
   else if( ( iCur == HB_LK_WHOLE || iCur == HB_LK_NUMBER ) &&
            ( iKind == HB_LK_WHOLE || iKind == HB_LK_NUMBER ) )
   {
      s_aList[ i ].iKind = HB_LK_NUMBER;
      return;
   }
   if( ! s_aList[ i ].iMixed )
   {
      char szNew[ 72 ];
      char szOld[ 72 ];
      hb_astListKindName( iKind, szType, szNew, sizeof( szNew ) );
      hb_astListKindName( iCur, szCur, szOld, sizeof( szOld ) );
      s_aList[ i ].iMixed = iLine;
      hb_snprintf( s_aList[ i ].szMixed, sizeof( s_aList[ i ].szMixed ), "%s beside %s",
                   szNew, szOld );
   }
}

/* An element of type szT, a type the scan knows, put into entry i */
static void hb_astListKind( int i, const char * szT, HB_TYPEENV * pEnv, int iLine )
{
   int iKind;

   if( hb_stricmp( szT, "NIL" ) == 0 )
      return;
   if( hb_stricmp( szT, "STRING" ) == 0 || hb_stricmp( szT, "CHARACTER" ) == 0 )
      iKind = HB_LK_STRING;
   else if( hb_stricmp( szT, "INTEGER" ) == 0 )
      iKind = HB_LK_WHOLE;
   else if( hb_stricmp( szT, "NUMERIC" ) == 0 )
      iKind = HB_LK_NUMBER;
   else if( hb_stricmp( szT, "LOGICAL" ) == 0 )
      iKind = HB_LK_LOGICAL;
   else if( hb_stricmp( szT, "DATE" ) == 0 || hb_stricmp( szT, "TIMESTAMP" ) == 0 )
      iKind = HB_LK_DATE;
   else if( hb_astIsArrayType( szT ) )
      iKind = HB_LK_ARRAY;
   else if( hb_astIsHashFamily( szT ) || hb_astHashValueType( szT ) )
      iKind = HB_LK_HASH;
   else if( hb_astIsRecordType( pEnv->pRefTab, szT ) )
      iKind = HB_LK_RECORD;
   else if( hb_astIsClassType( szT ) )
      iKind = HB_LK_CLASS;
   else
      iKind = HB_LK_OTHER;
   hb_astListAdd( i, iKind, szT, pEnv, iLine );
}

/* x put into an element of the `a` variable szName */
static void hb_astListElem( const char * szName, PHB_EXPR pVal, HB_TYPEENV * pEnv, int iLine )
{
   const char * szT;
   char         szWhat[ 160 ];
   int          i;

   if( ! pVal || ( i = hb_astListSlot( szName ) ) < 0 || pVal->ExprType == HB_ET_NIL )
      return;
   if( hb_astNumericConstant( pVal ) )   /* typed NUMERIC; a whole one is an int in C# */
   {
      hb_astListAdd( i, hb_astConstantHasFraction( pVal ) ? HB_LK_NUMBER : HB_LK_WHOLE,
                     NULL, pEnv, iLine );
      return;
   }
   szT = hb_astInferExprType( pVal, pEnv );
   if( ! szT || hb_stricmp( szT, "USUAL" ) == 0 || hb_stricmp( szT, "OBJECT" ) == 0 )
   {
      hb_astValueLabel( pVal, szWhat, sizeof( szWhat ) );
      hb_astListBlock( i, iLine, szWhat );
   }
   else
      hb_astListKind( i, szT, pEnv, iLine );
}

/* The whole `a` variable szName given pValue: `:=` or an initialiser */
static void hb_astListWhole( const char * szName, PHB_EXPR pValue, HB_TYPEENV * pEnv, int iLine )
{
   const char * szT;
   const char * szElem;
   char         szWhat[ 160 ];
   int          i;

   if( ! pValue || ( i = hb_astListSlot( szName ) ) < 0 || pValue->ExprType == HB_ET_NIL )
      return;
   if( pValue->ExprType == HB_ET_ARRAY )
   {
      PHB_EXPR pItem;
      for( pItem = pValue->value.asList.pExprList; pItem; pItem = pItem->pNext )
         hb_astListElem( szName, pItem, pEnv, iLine );
      return;
   }
   if( pValue->ExprType == HB_ET_FUNCALL && pValue->value.asFunCall.pFunName &&
       pValue->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
       hb_stricmp( pValue->value.asFunCall.pFunName->value.asSymbol.name, "ARRAY" ) == 0 )
   {
      hb_astListBlock( i, iLine, "Array(), a List<dynamic>" );
      return;
   }
   szT = hb_astInferExprType( pValue, pEnv );
   szElem = hb_astArrayElemType( szT );
   if( szElem )
      hb_astListKind( i, szElem, pEnv, iLine );
   else
   {
      char szLabel[ 140 ];
      hb_astValueLabel( pValue, szLabel, sizeof( szLabel ) );
      hb_snprintf( szWhat, sizeof( szWhat ), "an array from %s", szLabel );
      hb_astListBlock( i, iLine, szWhat );
   }
}

/* An `a` variable that may be given anything; szWhat says how */
static void hb_astListOther( const char * szName, int iLine, const char * szWhat )
{
   int i;

   if( ( i = hb_astListSlot( szName ) ) >= 0 )
      hb_astListBlock( i, iLine, szWhat );
}

/* The `a` variable pVal names put where C# holds it as dynamic: an array
   literal, a hash, an element or member of a type the scan does not know,
   another array, an untyped parameter. A List<string> or List<long> there
   reaches, at run time, the List<dynamic> a plain array is read back into,
   which cannot take it; szWhere says where. */
static void hb_astListEscape( PHB_EXPR pVal, int iLine, const char * szWhere )
{
   int i;

   if( pVal && pVal->ExprType == HB_ET_VARIABLE &&
       ( i = hb_astListSlot( pVal->value.asSymbol.name ) ) >= 0 && ! s_aList[ i ].iEscape )
   {
      s_aList[ i ].iEscape = iLine;
      hb_strncpy( s_aList[ i ].szEscape, szWhere, sizeof( s_aList[ i ].szEscape ) - 1 );
   }
}

/* Whether a type is one C# holds as dynamic: unknown, or USUAL */
static HB_BOOL hb_astListDynamic( const char * szType )
{
   return ! szType || hb_stricmp( szType, "USUAL" ) == 0;
}

/* The type of the C# field the generator makes of the file static szName
   (gencsharp.c, hb_csFileStaticType): its declaration's, else its
   initialiser's or its name's. The walk types an undeclared one by what
   each routine gives it, the field keeps its own. NULL when szName is no
   file static, or a parameter or local of the routine walked hides it. */
static const char * hb_astFileStaticFieldType( const char * szName, PHB_REFTAB pRefTab )
{
   PHB_AST_NODE pDecl;
   PHB_AST_NODE pFileBody;

   if( ! szName || ! s_pFileFuncs || s_pFileFuncs->type != HB_AST_FUNCTION ||
       ! ( pFileBody = s_pFileFuncs->value.asFunc.pBody ) || pFileBody->type != HB_AST_BLOCK )
      return NULL;
   if( s_pRefineFunc && s_pRefineFunc->type == HB_AST_FUNCTION )
   {
      PHB_HVAR     pVar;
      PHB_AST_NODE pBody = s_pRefineFunc->value.asFunc.pBody;
      for( pVar = s_pRefineFunc->value.asFunc.pParams; pVar; pVar = pVar->pNext )
         if( pVar->szName && hb_stricmp( pVar->szName, szName ) == 0 )
            return NULL;
      if( s_pRefineFunc != s_pFileFuncs && pBody && pBody->type == HB_AST_BLOCK )
         for( pDecl = pBody->value.asBlock.pFirst; pDecl; pDecl = pDecl->pNext )
            if( ( pDecl->type == HB_AST_LOCAL || pDecl->type == HB_AST_STATIC ) &&
                pDecl->value.asVar.szName && hb_stricmp( pDecl->value.asVar.szName, szName ) == 0 )
               return NULL;
   }
   for( pDecl = pFileBody->value.asBlock.pFirst; pDecl; pDecl = pDecl->pNext )
      if( pDecl->type == HB_AST_STATIC && pDecl->value.asVar.szName &&
          hb_stricmp( pDecl->value.asVar.szName, szName ) == 0 )
         return pDecl->value.asVar.szDeclType ?
                hb_astDeclCanon( pRefTab, pDecl->value.asVar.szDeclType ) :
                hb_astInferType( szName, pDecl->value.asVar.pInit );
   return NULL;
}

/* A typed list (ARRAY<STRING>, ARRAY<INTEGER>, ARRAY<NUMERIC>, or a list
   of them), whatever holds it, put where C# holds a plain array's
   List<dynamic> or a dynamic: szDest is the type of where it goes (NULL
   for dynamic), szWhere names that. C# cannot make a List<dynamic> of a
   List<string>: a plain array variable, member or parameter given one is
   W0041 (the static AClone() copied Set3rdPartyMessage()'s list into
   threw), the build failing or, through dynamic, the run. A dynamic
   variable, member or parameter holds one as it is (ToString() reads it
   so); an element of a plain array or a hash's value (fSlot) is often
   read back as a row, which throws (the state hash StateFileValue()
   walks), but only where it is: LIST-SLOT, audit only. A `{ … }` literal
   is checked element by element against where it goes, as the generator
   types it (hb_csExpectLiteral): a record's field by its type, a list's
   element by the list's, a shape's value by its key's, a plain array's
   element or a hash's value as a dynamic slot. A typed destination is the
   declared checks' (W0041). */
static void hb_astEscapeCheckExpr( const char * szDest, HB_BOOL fSlot, PHB_EXPR pExpr,
                                   HB_TYPEENV * pEnv, int iLine, const char * szWhere )
{
   const char * szT;

   if( ! pExpr )
      return;
   while( ( pExpr->ExprType == HB_ET_LIST || pExpr->ExprType == HB_ET_ARGLIST ) &&
          pExpr->value.asList.pExprList && ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   if( pExpr->ExprType == HB_ET_ARRAY )
   {
      HB_BOOL      fRecord = szDest && pEnv->pRefTab &&
                             hb_astIsRecordType( pEnv->pRefTab, szDest );
      const char * szElem = fRecord ? NULL : hb_astArrayElemType( szDest );
      PHB_EXPR     pItem;
      int          i = 1;
      for( pItem = pExpr->value.asList.pExprList; pItem; pItem = pItem->pNext, i++ )
         hb_astEscapeCheckExpr( fRecord ? hb_astRecordFieldType( pEnv->pRefTab, szDest, i ) :
                                szElem, HB_TRUE, pItem, pEnv, iLine, "put into an array literal" );
      return;
   }
   if( pExpr->ExprType == HB_ET_IIF )
   {
      /* iif( cond, a, b ): either value may be what goes there */
      PHB_EXPR pItem = pExpr->value.asList.pExprList;
      for( pItem = pItem ? pItem->pNext : NULL; pItem; pItem = pItem->pNext )
         hb_astEscapeCheckExpr( szDest, fSlot, pItem, pEnv, iLine, szWhere );
      return;
   }
   if( pExpr->ExprType == HB_ET_HASH )
   {
      /* a shape's literal: each value goes to its key's declared type */
      HB_BOOL      fShape = szDest && pEnv->pRefTab &&
                            hb_astIsShapeType( pEnv->pRefTab, szDest );
      const char * szVal = fShape ? NULL : hb_astHashValueType( szDest );
      PHB_EXPR     pItem;
      PHB_EXPR     pKey = NULL;         /* keys and values alternate */
      for( pItem = pExpr->value.asList.pExprList; pItem; pItem = pItem->pNext )
      {
         if( ! pKey )
         {
            pKey = pItem;
            continue;
         }
         if( fShape )
         {
            int iPos = hb_astShapeIndexPos( pEnv->pRefTab, szDest, pKey );
            if( iPos )
               hb_astEscapeCheckExpr( hb_astRecordFieldType( pEnv->pRefTab, szDest, iPos ),
                                      HB_FALSE, pItem, pEnv, iLine, "given to a shape's key" );
         }
         else
            hb_astEscapeCheckExpr( szVal, HB_TRUE, pItem, pEnv, iLine, "put into a hash" );
         pKey = NULL;
      }
      return;
   }
   if( pExpr->ExprType == HB_ET_NIL ||
       ( hb_astListDynamic( szDest ) ? ! fSlot : hb_stricmp( szDest, "ARRAY" ) != 0 ) )
      return;
   szT = hb_astInferExprType( pExpr, pEnv );
   /* A record in a dynamic slot is the same hazard: an object in C#, an
      array to whoever subscripts it there. An `a` variable given one takes
      its type, so only the slot is named. */
   if( szT && pEnv->pRefTab && hb_astIsRecordType( pEnv->pRefTab, szT ) )
   {
      if( hb_astListDynamic( szDest ) && hb_auditActive() )
      {
         char szLabel[ 140 ];
         char szMsg[ 360 ];
         char szSym[ 320 ];
         hb_astValueLabel( pExpr, szLabel, sizeof( szLabel ) );
         hb_snprintf( szSym, sizeof( szSym ), "%s:%s", pEnv->szFuncKey, szLabel );
         hb_snprintf( szMsg, sizeof( szMsg ), "%s, a record %s, %s: subscripted there "
                      "as an array, it throws", szLabel, szT, szWhere );
         hb_auditEmit( "LIST-SLOT", pEnv->szFile, iLine, szSym, szMsg,
                       "put its fields there, or type the container (a record, a "
                       "typed list or hash)" );
      }
      return;
   }
   if( szT && hb_astIsTypedList( szT ) )
   {
      char szLabel[ 140 ];
      char szMsg[ 360 ];
      hb_astValueLabel( pExpr, szLabel, sizeof( szLabel ) );
      if( ! hb_astListDynamic( szDest ) )
      {
         hb_snprintf( szMsg, sizeof( szMsg ),
                      "%s, an %s, %s, a plain array: C# holds a List<dynamic> there, "
                      "which takes no typed list", szLabel, szT, szWhere );
         hb_astDeclWarn( "W0041", pEnv->szFile, iLine, szLabel, szMsg );
      }
      else if( hb_auditActive() )
      {
         /* LIST-SLOT (audit only, as ARG-DYNAMIC): a dynamic slot holds it,
            and it throws only where something reads it back as a plain
            array, which the scan cannot see */
         char szSym[ 320 ];
         hb_snprintf( szSym, sizeof( szSym ), "%s:%s", pEnv->szFuncKey, szLabel );
         hb_snprintf( szMsg, sizeof( szMsg ), "%s, an %s, %s: read back as a plain "
                      "array, it throws", szLabel, szT, szWhere );
         hb_auditEmit( "LIST-SLOT", pEnv->szFile, iLine, szSym, szMsg,
                       "check every reader takes it element by element, or type the "
                       "container (a record, a typed list or hash)" );
      }
   }
}

/* The variable an array-changing call's first argument names, or NULL;
   *ppVal the element it puts in (AAdd()'s second, hb_AIns()'s third,
   AFill()'s second), NULL for none */
static const char * hb_astListCall( const char * szFunc, PHB_EXPR pParms, PHB_EXPR * ppVal )
{
   PHB_EXPR pArr = ( pParms && ( pParms->ExprType == HB_ET_LIST ||
                                 pParms->ExprType == HB_ET_ARGLIST ) ) ?
                   pParms->value.asList.pExprList : pParms;
   int      iVal;

   *ppVal = NULL;
   if( ! szFunc || ! pArr || pArr->ExprType != HB_ET_VARIABLE )
      return NULL;
   if( hb_stricmp( szFunc, "AADD" ) == 0 || hb_stricmp( szFunc, "AFILL" ) == 0 )
      iVal = 1;
   else if( hb_stricmp( szFunc, "HB_AINS" ) == 0 || hb_stricmp( szFunc, "AINS" ) == 0 )
      iVal = 2;
   else
      return NULL;
   *ppVal = pArr;
   while( *ppVal && iVal-- > 0 )
      *ppVal = ( *ppVal )->pNext;
   return pArr->value.asSymbol.name;
}

/* The routine's rows, once it is walked: its own undeclared LOCALs and
   STATICs still a plain ARRAY */
static void hb_astListEmit( PHB_AST_NODE pBody, HB_TYPEENV * pEnv )
{
   int i;

   if( ! hb_auditActive() || ! pBody || ! pEnv->szFuncKey[ 0 ] )
      return;
   for( i = 0; i < s_iList; i++ )
   {
      const char * szName = s_aList[ i ].szName;
      const char * szT = hb_typeEnvGet( pEnv, szName );
      const char * szCat;
      const char * szOne;
      int          iKind = s_aList[ i ].iKind;
      char         szHolds[ 96 ];
      char         szSym[ 320 ];
      char         szDetail[ 400 ];
      char         szFix[ 200 ];
      int          iDecl = 0;
      /* a list of strings or whole numbers would be a List<string> or a
         List<long>, which cannot go where C# holds it as dynamic; a list
         of a class stays a List<dynamic>, which can */
      HB_BOOL      fEscapes = s_aList[ i ].iEscape && ! s_aList[ i ].iMixed &&
                              ( iKind == HB_LK_STRING || iKind == HB_LK_WHOLE );

      if( ! szT || strcmp( szT, "ARRAY" ) != 0 ||
          ! hb_astWidenLocal( pBody, szName, &iDecl ) )
         continue;
      hb_snprintf( szSym, sizeof( szSym ), "%s:%s", pEnv->szFuncKey, szName );
      szHolds[ 0 ] = '\0';
      if( iKind )
         hb_astListKindName( iKind, s_aList[ i ].szType, szHolds, sizeof( szHolds ) );
      /* A-LOCAL: every undeclared `a` local, and what it holds */
      if( s_aList[ i ].iMixed )
         hb_snprintf( szDetail, sizeof( szDetail ), "mixed; line %d: %s",
                      s_aList[ i ].iMixed, s_aList[ i ].szMixed );
      else if( fEscapes )
         hb_snprintf( szDetail, sizeof( szDetail ), "%s, escapes; line %d: %s",
                      szHolds, s_aList[ i ].iEscape, s_aList[ i ].szEscape );
      else if( s_aList[ i ].iBlock )
         hb_snprintf( szDetail, sizeof( szDetail ), "%s%sunproven; line %d: %s",
                      szHolds, iKind ? ", " : "", s_aList[ i ].iBlock, s_aList[ i ].szBlock );
      else if( iKind )
         hb_strncpy( szDetail, szHolds, sizeof( szDetail ) - 1 );
      else
         hb_strncpy( szDetail, "nothing put in", sizeof( szDetail ) - 1 );
      hb_auditCensus( "A-LOCAL", pEnv->szFile, iDecl, szSym, szDetail );

      /* a typed list or an array of whole numbers to be */
      if( s_aList[ i ].iMixed )
         continue;
      if( fEscapes )
      {
         hb_snprintf( szDetail, sizeof( szDetail ), "%s holds %s, and at line %d is %s",
                      szName, szHolds, s_aList[ i ].iEscape, s_aList[ i ].szEscape );
         hb_auditEmit( "LIST-ESCAPES", pEnv->szFile, s_aList[ i ].iEscape, szSym, szDetail,
                       "type where it goes first (a record, a typed member or "
                       "parameter), then give it its array name" );
         continue;
      }
      switch( iKind )
      {
         case HB_LK_STRING:
            szCat = "LIST-STRING";
            szOne = "a string";
            hb_strncpy( szFix, "an `ac` name, a List<string>", sizeof( szFix ) - 1 );
            break;
         case HB_LK_WHOLE:
            szCat = "LIST-INTEGER";
            szOne = "a whole number";
            hb_strncpy( szFix, "an `ai` name, a List<long>", sizeof( szFix ) - 1 );
            break;
         case HB_LK_CLASS:
            szCat = "LIST-CLASS";
            szOne = s_aList[ i ].szType;
            hb_snprintf( szFix, sizeof( szFix ), "AS ARRAY OF CLASS %s", s_aList[ i ].szType );
            break;
         default:
            continue;
      }
      if( ! s_aList[ i ].iBlock )
      {
         hb_snprintf( szDetail, sizeof( szDetail ), "every element put into %s is %s",
                      szName, szOne );
         hb_auditEmit( szCat, pEnv->szFile, iDecl, szSym, szDetail, szFix );
      }
      else
      {
         char szThen[ 200 ];
         hb_snprintf( szDetail, sizeof( szDetail ), "%s holds %s, and at line %d %s",
                      szName, szHolds, s_aList[ i ].iBlock, s_aList[ i ].szBlock );
         hb_snprintf( szThen, sizeof( szThen ), "type that value, then %s", szFix );
         hb_auditEmit( "LIST-BLOCKED", pEnv->szFile, s_aList[ i ].iBlock, szSym, szDetail, szThen );
      }
   }
}

/* ---- EXACT-BLANKS: a string comparison SET EXACT can change (audit only) ----
   EasiPOS runs with SET EXACT ON (startup.prg), under which Harbour's
   `!=`, `<>`, `<`, `<=`, `>`, `>=` and AScan() of a string ignore the
   trailing blanks the longer operand has past the shorter one's length;
   the C# compares exactly (Alex, 2026-09-19), as `==` does in both. Such a
   comparison can come out differently when a side may carry trailing
   blanks. Each operand is trimmed (a literal with no trailing blank,
   AllTrim(), RTrim(), Trim(), hb_ntos(), Str(), StrZero(), DToS(), Time(),
   ValType(), Type(), Upper() or Lower() of a trimmed one, an ORM field,
   which both of the ORM's readers AllTrim(), a part of a value with no
   blank in it (`Left( Time(), 5 )`), two trimmed values joined, or a
   local every assignment of which is trimmed), padded (PadR(), PadC(),
   Space(), a literal ending in a blank) or unknown. Both sides trimmed
   cannot differ and make no row, nor does a test for NIL; otherwise the
   row's detail starts with the worse kind, padded or unknown. An AScan()'s
   elements are unknown; one with a block, or hb_AScan()'s lExact .T., is
   exact in both. */
#define HB_BK_TRIMMED 0
#define HB_BK_UNKNOWN 1
#define HB_BK_PADDED  2

static const char * s_szBlankKind[] = { "trimmed", "unknown", "padded" };

static PHB_EXPR hb_astUnparen( PHB_EXPR p )
{
   while( p && ( p->ExprType == HB_ET_LIST || p->ExprType == HB_ET_ARGLIST ) &&
          p->value.asList.pExprList && ! p->value.asList.pExprList->pNext )
      p = p->value.asList.pExprList;
   return p;
}

/* The first argument of a call */
static PHB_EXPR hb_astFirstArg( PHB_EXPR pCall )
{
   PHB_EXPR pParms = pCall->value.asFunCall.pParms;
   return pParms && ( pParms->ExprType == HB_ET_LIST || pParms->ExprType == HB_ET_ARGLIST ) ?
          pParms->value.asList.pExprList : pParms;
}

/* A routine's locals, each with what its assignments give it: trimmed
   when every one is, solid when every one has no blank in it at all. A
   local passed by reference or added to (`+=`) is unknown, as is a
   parameter, a static and anything else not declared LOCAL here. */
#define HB_BLANKVAR_MAX 256
static struct
{
   const char * szName;
   HB_BOOL      fAssigned;
   HB_BOOL      fUnknown;
   HB_BOOL      fUntrimmed;
   HB_BOOL      fUnsolid;
} s_aBlankVar[ HB_BLANKVAR_MAX ];
static int s_iBlankVar = 0;

static int hb_astBlankVarFind( const char * szName )
{
   int i;
   if( szName )
      for( i = 0; i < s_iBlankVar; i++ )
         if( hb_stricmp( s_aBlankVar[ i ].szName, szName ) == 0 )
            return i;
   return -1;
}

static int hb_astBlankKind( PHB_EXPR p, HB_TYPEENV * pEnv );

/* A value with no blank in it, so that any part of it has none either:
   Time(), DToS(), StrZero(), hb_ntos(), ValType(), a literal without one;
   Left(), Right(), SubStr(), Upper() and Lower() of such a value, such
   values joined, a local given only such values */
static HB_BOOL hb_astIsSolid( PHB_EXPR p, HB_TYPEENV * pEnv )
{
   static const char * s_aSolid[] = { "TIME", "DTOS", "STRZERO", "HB_NTOS", "VALTYPE", "TYPE" };
   static const char * s_aPart[] = { "LEFT", "RIGHT", "SUBSTR", "UPPER", "LOWER" };
   const char * szFn;
   int i;

   p = hb_astUnparen( p );
   if( ! p )
      return HB_FALSE;
   if( p->ExprType == HB_ET_STRING )
      return memchr( p->value.asString.string, ' ', p->nLength ) == NULL;
   if( p->ExprType == HB_EO_PLUS )
      return hb_astIsSolid( p->value.asOperator.pLeft, pEnv ) &&
             hb_astIsSolid( p->value.asOperator.pRight, pEnv );
   if( p->ExprType == HB_ET_IIF && p->value.asList.pExprList &&
       p->value.asList.pExprList->pNext && p->value.asList.pExprList->pNext->pNext )
      return hb_astIsSolid( p->value.asList.pExprList->pNext, pEnv ) &&
             hb_astIsSolid( p->value.asList.pExprList->pNext->pNext, pEnv );
   if( p->ExprType == HB_ET_VARIABLE )
   {
      i = hb_astBlankVarFind( p->value.asSymbol.name );
      return i >= 0 && s_aBlankVar[ i ].fAssigned && ! s_aBlankVar[ i ].fUnknown &&
             ! s_aBlankVar[ i ].fUnsolid;
   }
   if( p->ExprType != HB_ET_FUNCALL || ! p->value.asFunCall.pFunName ||
       p->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME ||
       ! ( szFn = p->value.asFunCall.pFunName->value.asSymbol.name ) )
      return HB_FALSE;
   for( i = 0; i < ( int ) HB_SIZEOFARRAY( s_aSolid ); i++ )
      if( hb_stricmp( szFn, s_aSolid[ i ] ) == 0 )
         return HB_TRUE;
   for( i = 0; i < ( int ) HB_SIZEOFARRAY( s_aPart ); i++ )
      if( hb_stricmp( szFn, s_aPart[ i ] ) == 0 )
         return hb_astIsSolid( hb_astFirstArg( p ), pEnv );
   return HB_FALSE;
}

static void hb_astBlankNoteLocal( const char * szName )
{
   if( ! szName || hb_astBlankVarFind( szName ) >= 0 || s_iBlankVar >= HB_BLANKVAR_MAX )
      return;
   memset( &s_aBlankVar[ s_iBlankVar ], 0, sizeof( s_aBlankVar[ 0 ] ) );
   s_aBlankVar[ s_iBlankVar++ ].szName = szName;
}

static void hb_astBlankNoteUnknown( const char * szName )
{
   int i = hb_astBlankVarFind( szName );
   if( i >= 0 )
      s_aBlankVar[ i ].fUnknown = HB_TRUE;
}

static void hb_astBlankNoteAssign( const char * szName, PHB_EXPR pRhs, HB_TYPEENV * pEnv )
{
   int i = hb_astBlankVarFind( szName );
   if( i < 0 )
      return;
   /* its own value on the right (`c := Left( c, 5 )`) says nothing new */
   s_aBlankVar[ i ].fAssigned = HB_TRUE;
   if( ! hb_astIsSolid( pRhs, pEnv ) )
      s_aBlankVar[ i ].fUnsolid = HB_TRUE;
   if( hb_astBlankKind( pRhs, pEnv ) != HB_BK_TRIMMED )
      s_aBlankVar[ i ].fUntrimmed = HB_TRUE;
}

static int hb_astBlankKind( PHB_EXPR p, HB_TYPEENV * pEnv )
{
   /* GetFlagC() is EasiPOS's flag reader, which returns its text
      right-trimmed (flags.prg) */
   static const char * s_aTrimmed[] = { "ALLTRIM", "RTRIM", "TRIM", "HB_NTOS", "STR",
                                        "STRZERO", "DTOS", "TIME", "VALTYPE", "TYPE",
                                        "GETFLAGC" };
   static const char * s_aPadded[] = { "PADR", "PADC", "SPACE" };
   const char * szFn;
   int          i;

   p = hb_astUnparen( p );
   if( ! p )
      return HB_BK_UNKNOWN;
   if( p->ExprType == HB_ET_STRING )
      return p->nLength > 0 && p->value.asString.string[ p->nLength - 1 ] == ' ' ?
             HB_BK_PADDED : HB_BK_TRIMMED;
   if( hb_astOrmFieldCs( p, pEnv ) )
      return HB_BK_TRIMMED;
   /* a local every assignment of which is trimmed */
   if( p->ExprType == HB_ET_VARIABLE )
   {
      i = hb_astBlankVarFind( p->value.asSymbol.name );
      return i >= 0 && s_aBlankVar[ i ].fAssigned && ! s_aBlankVar[ i ].fUnknown &&
             ! s_aBlankVar[ i ].fUntrimmed ? HB_BK_TRIMMED : HB_BK_UNKNOWN;
   }
   /* a part of a value with no blank in it; two trimmed values joined */
   if( hb_astIsSolid( p, pEnv ) )
      return HB_BK_TRIMMED;
   if( p->ExprType == HB_EO_PLUS )
      return hb_astBlankKind( p->value.asOperator.pLeft, pEnv ) == HB_BK_TRIMMED &&
             hb_astBlankKind( p->value.asOperator.pRight, pEnv ) == HB_BK_TRIMMED ?
             HB_BK_TRIMMED : HB_BK_UNKNOWN;
   /* IIF( l, a, b ): the worse of its two branches */
   if( p->ExprType == HB_ET_IIF && p->value.asList.pExprList &&
       p->value.asList.pExprList->pNext && p->value.asList.pExprList->pNext->pNext )
      return HB_MAX( hb_astBlankKind( p->value.asList.pExprList->pNext, pEnv ),
                     hb_astBlankKind( p->value.asList.pExprList->pNext->pNext, pEnv ) );
   if( p->ExprType != HB_ET_FUNCALL || ! p->value.asFunCall.pFunName ||
       p->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME ||
       ! ( szFn = p->value.asFunCall.pFunName->value.asSymbol.name ) )
      return HB_BK_UNKNOWN;
   for( i = 0; i < ( int ) HB_SIZEOFARRAY( s_aTrimmed ); i++ )
      if( hb_stricmp( szFn, s_aTrimmed[ i ] ) == 0 )
         return HB_BK_TRIMMED;
   for( i = 0; i < ( int ) HB_SIZEOFARRAY( s_aPadded ); i++ )
      if( hb_stricmp( szFn, s_aPadded[ i ] ) == 0 )
         return HB_BK_PADDED;
   if( hb_stricmp( szFn, "UPPER" ) == 0 || hb_stricmp( szFn, "LOWER" ) == 0 )
      return hb_astBlankKind( hb_astFirstArg( p ), pEnv );
   return HB_BK_UNKNOWN;
}

/* An operand as a row names it: a literal as written, an element by its
   array */
static void hb_astBlankLabel( PHB_EXPR p, char * szBuf, HB_SIZE nBuf )
{
   p = hb_astUnparen( p );
   if( p && p->ExprType == HB_ET_STRING )
   {
      /* the bytes a TSV row can hold as they are; a tab, a control or a
         high byte as \xNN */
      HB_SIZE n, nOut = 0;
      szBuf[ nOut++ ] = '"';
      for( n = 0; n < p->nLength && n < 40 && nOut + 8 < nBuf; n++ )
      {
         unsigned char c = ( unsigned char ) p->value.asString.string[ n ];
         if( c >= 0x20 && c < 0x7F )
            szBuf[ nOut++ ] = ( char ) c;
         else
            nOut += hb_snprintf( szBuf + nOut, nBuf - nOut, "\\x%02X", c );
      }
      if( n < p->nLength && nOut + 5 < nBuf )
      {
         memcpy( szBuf + nOut, "...", 3 );
         nOut += 3;
      }
      szBuf[ nOut++ ] = '"';
      szBuf[ nOut ] = '\0';
   }
   else if( p && p->ExprType == HB_ET_ARRAYAT && p->value.asList.pExprList )
   {
      char szBase[ 140 ];
      hb_astBlankLabel( p->value.asList.pExprList, szBase, sizeof( szBase ) );
      hb_snprintf( szBuf, nBuf, "%s[...]", szBase );
   }
   else
      hb_astValueLabel( p, szBuf, nBuf );
}

static HB_BOOL hb_astIsStrType( const char * szT )
{
   return szT && ( hb_stricmp( szT, "STRING" ) == 0 || hb_stricmp( szT, "CHARACTER" ) == 0 );
}

static HB_BOOL hb_astIsUnknownType( const char * szT )
{
   return ! szT || hb_stricmp( szT, "USUAL" ) == 0;
}

static void hb_astBlankRow( int iKind, const char * szLeft, const char * szOp,
                            const char * szRight, HB_TYPEENV * pEnv, int iLine )
{
   char szSym[ 320 ];
   char szDetail[ 400 ];

   if( szRight )
   {
      hb_snprintf( szSym, sizeof( szSym ), "%s:%s %s %s", pEnv->szFuncKey, szLeft, szOp, szRight );
      hb_snprintf( szDetail, sizeof( szDetail ), "%s; %s %s %s",
                   s_szBlankKind[ iKind ], szLeft, szOp, szRight );
   }
   else
   {
      hb_snprintf( szSym, sizeof( szSym ), "%s:%s( %s )", pEnv->szFuncKey, szOp, szLeft );
      hb_snprintf( szDetail, sizeof( szDetail ), "%s; %s( %s ), the elements unknown",
                   s_szBlankKind[ iKind ], szOp, szLeft );
   }
   hb_auditEmit( "EXACT-BLANKS", pEnv->szFile, iLine, szSym, szDetail,
                 "RTrim() the side that may carry blanks; !Empty( x ) for x != \"\"" );
}

/* `l <op> r`: a row when it compares strings and a side may carry blanks */
static void hb_astExactBlanks( PHB_EXPR pExpr, HB_TYPEENV * pEnv, int iLine )
{
   static const char * s_szOps[] = { "!=", "<", ">", "<=", ">=" };
   PHB_EXPR     pLeft = pExpr->value.asOperator.pLeft;
   PHB_EXPR     pRight = pExpr->value.asOperator.pRight;
   const char * szL;
   const char * szR;
   const char * szOp;
   char         szLeft[ 160 ];
   char         szRight[ 160 ];
   int          iKind;

   if( ! hb_auditActive() || ! pLeft || ! pRight || ! pEnv->szFuncKey[ 0 ] ||
       hb_astUnparen( pLeft )->ExprType == HB_ET_NIL ||
       hb_astUnparen( pRight )->ExprType == HB_ET_NIL )   /* a test for NIL */
      return;
   switch( pExpr->ExprType )
   {
      case HB_EO_NE: szOp = s_szOps[ 0 ]; break;
      case HB_EO_LT: szOp = s_szOps[ 1 ]; break;
      case HB_EO_GT: szOp = s_szOps[ 2 ]; break;
      case HB_EO_LE: szOp = s_szOps[ 3 ]; break;
      case HB_EO_GE: szOp = s_szOps[ 4 ]; break;
      default:       return;
   }
   szL = hb_astInferExprType( pLeft, pEnv );
   szR = hb_astInferExprType( pRight, pEnv );
   if( ! ( ( hb_astIsStrType( szL ) && ( hb_astIsStrType( szR ) || hb_astIsUnknownType( szR ) ) ) ||
           ( hb_astIsStrType( szR ) && hb_astIsUnknownType( szL ) ) ) )
      return;
   iKind = HB_MAX( hb_astBlankKind( pLeft, pEnv ), hb_astBlankKind( pRight, pEnv ) );
   if( iKind == HB_BK_TRIMMED )
      return;
   hb_astBlankLabel( pLeft, szLeft, sizeof( szLeft ) );
   hb_astBlankLabel( pRight, szRight, sizeof( szRight ) );
   hb_astBlankRow( iKind, szLeft, szOp, szRight, pEnv, iLine );
}

/* AScan( a, <string> ) and hb_AScan() without lExact .T.: the value against
   elements the scan cannot see */
static void hb_astExactBlanksScan( const char * szFunc, PHB_EXPR pCall,
                                   HB_TYPEENV * pEnv, int iLine )
{
   PHB_EXPR pArr;
   PHB_EXPR pVal;
   char     szArr[ 140 ];
   char     szVal[ 140 ];
   char     szArgs[ 300 ];
   int      iKind;

   if( ! hb_auditActive() || ! szFunc || ! pEnv->szFuncKey[ 0 ] ||
       ( hb_stricmp( szFunc, "ASCAN" ) != 0 && hb_stricmp( szFunc, "HB_ASCAN" ) != 0 ) )
      return;
   pArr = hb_astFirstArg( pCall );
   pVal = pArr ? pArr->pNext : NULL;
   if( ! pVal || ! hb_astIsStrType( hb_astInferExprType( pVal, pEnv ) ) )
      return;
   if( hb_stricmp( szFunc, "HB_ASCAN" ) == 0 && pVal->pNext && pVal->pNext->pNext &&
       pVal->pNext->pNext->pNext && pVal->pNext->pNext->pNext->ExprType == HB_ET_LOGICAL &&
       pVal->pNext->pNext->pNext->value.asLogical )
      return;
   iKind = HB_MAX( HB_BK_UNKNOWN, hb_astBlankKind( pVal, pEnv ) );
   hb_astBlankLabel( pArr, szArr, sizeof( szArr ) );
   hb_astBlankLabel( pVal, szVal, sizeof( szVal ) );
   hb_snprintf( szArgs, sizeof( szArgs ), "%s, %s", szArr, szVal );
   hb_astBlankRow( iKind, szArgs, hb_stricmp( szFunc, "HB_ASCAN" ) == 0 ? "hb_AScan" : "AScan",
                   NULL, pEnv, iLine );
}

/* ---- DEC-FIELD-WRITE (audit only; audit.py moves the rows out) ----
   Every write to an ORM field declared with decimals, with the kind of
   value it writes: whole (a whole number the scan proves), constant (a
   literal with no fraction, a reset), fraction (a division, a power, a
   literal with one, a field with decimals, /= %= ^=), number (a number
   the scan cannot prove either way: an `n` variable, Round()) or unknown.
   audit.py turns them into notes/decimal-fields.tsv, a row per field: one
   the POS writes only whole numbers into is a candidate for N n,0 (plan
   E21). */
static void hb_astDecFieldWrite( PHB_EXPR pExpr, HB_TYPEENV * pEnv, int iLine )
{
   PHB_EXPR     pLhs = pExpr->value.asOperator.pLeft;
   PHB_EXPR     pValue = pExpr->value.asOperator.pRight;
   char         szSym[ 160 ];
   char         szShape[ 64 ];
   char         szOther[ 160 ];
   char         szOtherShape[ 64 ];
   char         szFrom[ 160 ];
   char         szDetail[ 400 ];
   const char * szKind;
   int          iDec = 0;
   int          iOtherDec = 0;

   if( ! hb_auditActive() || ! pLhs || ! pValue || pLhs->ExprType != HB_ET_SEND ||
       ! hb_astFieldRow( pLhs, pEnv, HB_FALSE, szSym, sizeof( szSym ),
                         szShape, sizeof( szShape ), &iDec, NULL ) || iDec <= 0 )
      return;
   /* `oT:nX := oT:nX + v`: what is added */
   if( pExpr->ExprType == HB_EO_ASSIGN &&
       ( pValue->ExprType == HB_EO_PLUS || pValue->ExprType == HB_EO_MINUS ) )
   {
      if( hb_astSameSend( pValue->value.asOperator.pLeft, pLhs ) )
         pValue = pValue->value.asOperator.pRight;
      else if( pValue->ExprType == HB_EO_PLUS &&
               hb_astSameSend( pValue->value.asOperator.pRight, pLhs ) )
         pValue = pValue->value.asOperator.pLeft;
   }
   if( ! pValue )
      return;
   if( pExpr->ExprType == HB_EO_DIVEQ || pExpr->ExprType == HB_EO_MODEQ ||
       pExpr->ExprType == HB_EO_EXPEQ )
      szKind = "fraction";
   else if( hb_astNumericConstant( pValue ) )
      szKind = hb_astConstantHasFraction( pValue ) ? "fraction" : "constant";
   else if( hb_astMayHoldFraction( pValue ) ||
            ( hb_astFieldRow( pValue, pEnv, HB_FALSE, szOther, sizeof( szOther ),
                              szOtherShape, sizeof( szOtherShape ), &iOtherDec, NULL ) &&
              iOtherDec > 0 ) )
      szKind = "fraction";
   else if( hb_astWholeValue( pValue, pEnv, NULL ) )
      szKind = "whole";
   else
   {
      const char * szT = hb_astInferExprType( pValue, pEnv );
      szKind = ! szT ? "unknown"
             : strcmp( szT, "INTEGER" ) == 0 ? "whole"
             : strcmp( szT, "NUMERIC" ) == 0 ? "number" : "unknown";
   }
   if( pValue->ExprType == HB_ET_VARIABLE || pValue->ExprType == HB_ET_SEND ||
       pValue->ExprType == HB_ET_FUNCALL )
      hb_astWholeLabel( pValue, szFrom, sizeof( szFrom ) );
   else
      hb_strncpy( szFrom, hb_astNumericConstant( pValue ) ? "a literal" : "an expression",
                  sizeof( szFrom ) - 1 );
   hb_snprintf( szDetail, sizeof( szDetail ), "%s; %s; %s", szShape, szKind, szFrom );
   hb_auditEmit( "DEC-FIELD-WRITE", pEnv->szFile, iLine, szSym, szDetail, "" );
}

static void hb_astRefineBlock( PHB_AST_NODE pNode, HB_TYPEENV * pEnv )
{
   PHB_AST_NODE pStmt;

   if( ! pNode || pNode->type != HB_AST_BLOCK )
      return;

   pStmt = pNode->value.asBlock.pFirst;
   while( pStmt )
   {
      int iLine = pStmt->iLine;
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            hb_astRefineExpr( pStmt->value.asExprStmt.pExpr, pEnv, iLine );
            break;
         case HB_AST_RETURN:
            hb_astWholeDecimalReturn( pStmt->value.asReturn.pExpr, pEnv, iLine );
            hb_astRefineExpr( pStmt->value.asReturn.pExpr, pEnv, iLine );
            break;
         case HB_AST_QOUT:
         case HB_AST_QQOUT:
            hb_astRefineExpr( pStmt->value.asQOut.pExprList, pEnv, iLine );
            break;
         case HB_AST_IF:
            hb_astRefineExpr( pStmt->value.asIf.pCondition, pEnv, iLine );
            hb_astRefineBlock( pStmt->value.asIf.pThen, pEnv );
            {
               PHB_AST_NODE p = pStmt->value.asIf.pElseIfs;
               while( p )
               {
                  hb_astRefineExpr( p->value.asElseIf.pCondition, pEnv, p->iLine );
                  hb_astRefineBlock( p->value.asElseIf.pBody, pEnv );
                  p = p->pNext;
               }
            }
            hb_astRefineBlock( pStmt->value.asIf.pElse, pEnv );
            break;
         case HB_AST_DOWHILE:
            hb_astRefineExpr( pStmt->value.asWhile.pCondition, pEnv, iLine );
            hb_astRefineBlock( pStmt->value.asWhile.pBody, pEnv );
            break;
         case HB_AST_FOR:
            if( pStmt->value.asFor.szVar )
            {
               hb_astWidenWrite( pStmt->value.asFor.szVar, pStmt->value.asFor.pStart,
                                 HB_EO_ASSIGN, pEnv, iLine );
               if( pStmt->value.asFor.pStep )
                  hb_astWidenWrite( pStmt->value.asFor.szVar, pStmt->value.asFor.pStep,
                                    HB_EO_PLUSEQ, pEnv, iLine );
            }
            hb_astRefineExpr( pStmt->value.asFor.pStart, pEnv, iLine );
            hb_astRefineExpr( pStmt->value.asFor.pEnd,   pEnv, iLine );
            hb_astRefineExpr( pStmt->value.asFor.pStep,  pEnv, iLine );
            hb_astRefineBlock( pStmt->value.asFor.pBody, pEnv );
            break;
         case HB_AST_FOREACH:
         {
            PHB_EXPR pVar = pStmt->value.asForEach.pVar;
            if( pVar && ( pVar->ExprType == HB_ET_ARGLIST || pVar->ExprType == HB_ET_LIST ) )
               pVar = pVar->value.asList.pExprList && ! pVar->value.asList.pExprList->pNext ?
                      pVar->value.asList.pExprList : NULL;
            if( pVar && ( pVar->ExprType == HB_ET_VARIABLE || pVar->ExprType == HB_ET_VARREF ) )
            {
               hb_astWidenOther( pVar->value.asSymbol.name, iLine, "a FOR EACH element" );
               hb_astListOther( pVar->value.asSymbol.name, iLine, "a FOR EACH element" );
            }
            hb_astRefineExpr( pStmt->value.asForEach.pEnum, pEnv, iLine );
            hb_astRefineBlock( pStmt->value.asForEach.pBody, pEnv );
            break;
         }
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE p = pStmt->value.asDoCase.pCases;
            while( p )
            {
               hb_astRefineExpr( p->value.asCase.pCondition, pEnv, p->iLine );
               hb_astRefineBlock( p->value.asCase.pBody, pEnv );
               p = p->pNext;
            }
            hb_astRefineBlock( pStmt->value.asDoCase.pOtherwise, pEnv );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE p = pStmt->value.asSwitch.pCases;
            hb_astRefineExpr( pStmt->value.asSwitch.pSwitch, pEnv, iLine );
            while( p )
            {
               hb_astRefineExpr( p->value.asCase.pCondition, pEnv, p->iLine );
               hb_astRefineBlock( p->value.asCase.pBody, pEnv );
               p = p->pNext;
            }
            hb_astRefineBlock( pStmt->value.asSwitch.pDefault, pEnv );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_astWidenOther( pStmt->value.asSeq.szRecoverVar, iLine, "a RECOVER USING value" );
            hb_astListOther( pStmt->value.asSeq.szRecoverVar, iLine, "a RECOVER USING value" );
            hb_astRefineBlock( pStmt->value.asSeq.pBody, pEnv );
            hb_astRefineBlock( pStmt->value.asSeq.pRecover, pEnv );
            hb_astRefineBlock( pStmt->value.asSeq.pAlways, pEnv );
            break;
         case HB_AST_WITHOBJECT:
            hb_astRefineExpr( pStmt->value.asWithObj.pObject, pEnv, iLine );
            hb_astRefineBlock( pStmt->value.asWithObj.pBody, pEnv );
            break;
         case HB_AST_BREAK:
            hb_astRefineExpr( pStmt->value.asBreak.pExpr, pEnv, iLine );
            break;
         case HB_AST_LOCAL:
         case HB_AST_STATIC:
         case HB_AST_PUBLIC:
         case HB_AST_PRIVATE:
            if( pStmt->type == HB_AST_LOCAL || pStmt->type == HB_AST_STATIC )
            {
               hb_astWholeDecimalInit( pStmt->value.asVar.szName,
                                       pStmt->value.asVar.pInit, pEnv, iLine );
               if( pStmt->value.asVar.pInit && ! pStmt->value.asVar.fArrayDim )
               {
                  hb_astWidenWrite( pStmt->value.asVar.szName, pStmt->value.asVar.pInit,
                                    HB_EO_ASSIGN, pEnv, iLine );
                  hb_astListWhole( pStmt->value.asVar.szName, pStmt->value.asVar.pInit,
                                   pEnv, iLine );
                  {
                     char szWhere[ 160 ];
                     hb_snprintf( szWhere, sizeof( szWhere ), "given to %s",
                                  pStmt->value.asVar.szName );
                     hb_astEscapeCheckExpr( hb_typeEnvGet( pEnv, pStmt->value.asVar.szName ),
                                            HB_FALSE, pStmt->value.asVar.pInit, pEnv, iLine,
                                            szWhere );
                  }
               }
               else if( pStmt->value.asVar.fArrayDim )
                  hb_astListOther( pStmt->value.asVar.szName, iLine,
                                   "LOCAL a[ n ], a List<dynamic>" );
            }
            hb_astRefineExpr( pStmt->value.asVar.pInit, pEnv, iLine );
            break;
         default:
            break;
      }
      pStmt = pStmt->pNext;
   }
}

/* W0051: `@Name()` of a function this build has not. The emitter names
   a function it knows through nameof(), which the C# compiler checks;
   one it does not know goes to FuncPtr() as a string, and fails when the
   line runs (hb_threadStart( @InitHeadlessSystemTray() ), a routine the
   C# build had guarded out). Known: a function of this file, one the
   reftab has defined, one of the runtime or a library (the .hbx set).
   Decided by the scan's last pass, when the reftab holds every function
   (scan.py's LAST_PASS_CODES); without a reftab nothing is said. */
static void hb_astFunRefCheck( const char * szName, const char * szFile, int iLine )
{
   PHB_AST_NODE pF;
   char szMsg[ 256 ];

   if( ! szName || ! s_pPropRefTab )
      return;
   for( pF = s_pFileFuncs; pF; pF = pF->pNext )
      if( pF->type == HB_AST_FUNCTION && pF->value.asFunc.szName &&
          hb_stricmp( pF->value.asFunc.szName, szName ) == 0 )
         return;
   if( hb_refTabIsDefinedFunc( s_pPropRefTab, szName ) || hb_hbxCanonLookup( szName ) )
      return;
   hb_snprintf( szMsg, sizeof( szMsg ),
                "'@%s()' names a function this build does not define: "
                "the reference would fail when the line runs", szName );
   hb_astDeclWarn( "W0051", szFile, iLine, szName, szMsg );
}

static void hb_astRefineExpr( PHB_EXPR pExpr, HB_TYPEENV * pEnv, int iLine )
{
   if( ! pExpr )
      return;

   switch( pExpr->ExprType )
   {
      case HB_ET_FUNCALL:
      {
         const char * szName = NULL;
         if( pExpr->value.asFunCall.pFunName &&
             pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
            szName = pExpr->value.asFunCall.pFunName->value.asSymbol.name;

         hb_astRefineArgList( szName, pExpr->value.asFunCall.pParms,
                              pEnv, iLine );
         hb_astExactBlanksScan( szName, pExpr, pEnv, iLine );
         /* Recurse into args too (nested calls). */
         {
            PHB_EXPR pParms = pExpr->value.asFunCall.pParms;
            if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                            pParms->ExprType == HB_ET_ARGLIST ) )
            {
               PHB_EXPR p = pParms->value.asList.pExprList;
               PHB_EXPR pDefaulted = NULL;
               /* hb_default( @nX, <value> ) gives nX that value, which
                  is what it writes, not an @ that could write anything */
               if( szName && hb_stricmp( szName, "HB_DEFAULT" ) == 0 &&
                   p && p->ExprType == HB_ET_VARREF && p->pNext )
               {
                  hb_astWidenWrite( p->value.asSymbol.name, p->pNext,
                                    HB_EO_ASSIGN, pEnv, iLine );
                  hb_astListWhole( p->value.asSymbol.name, p->pNext, pEnv, iLine );
                  pDefaulted = p;
               }
               /* AAdd( a, x ), hb_AIns( a, n, x ), AFill( a, x ): x put
                  into the `a` variable */
               {
                  PHB_EXPR pVal;
                  const char * szArr = hb_astListCall( szName, pParms, &pVal );
                  if( szArr && pVal )
                     hb_astListElem( szArr, pVal, pEnv, iLine );
               }
               /* and an `a` variable put so into an array whose elements C#
                  holds as dynamic */
               if( szName && ( hb_stricmp( szName, "AADD" ) == 0 ||
                               hb_stricmp( szName, "AFILL" ) == 0 ||
                               hb_stricmp( szName, "HB_AINS" ) == 0 ||
                               hb_stricmp( szName, "AINS" ) == 0 ) && p && p->pNext )
               {
                  PHB_EXPR pVal = p->pNext;
                  if( hb_stricmp( szName, "AADD" ) != 0 && hb_stricmp( szName, "AFILL" ) != 0 )
                     pVal = pVal->pNext;
                  if( pVal )
                  {
                     const char * szElem =
                        hb_astArrayElemType( hb_astInferExprType( p, pEnv ) );
                     char szWhere[ 160 ];
                     if( p->ExprType == HB_ET_VARIABLE )
                        hb_snprintf( szWhere, sizeof( szWhere ), "added to %s",
                                     p->value.asSymbol.name );
                     else
                        hb_strncpy( szWhere, "added to another array", sizeof( szWhere ) - 1 );
                     if( hb_astListDynamic( szElem ) )
                        hb_astListEscape( pVal, iLine, szWhere );
                     hb_astEscapeCheckExpr( szElem, HB_TRUE, pVal, pEnv, iLine, szWhere );
                  }
               }
               while( p )
               {
                  if( p != pDefaulted )
                     hb_astRefineExpr( p, pEnv, iLine );
                  p = p->pNext;
               }
            }
         }
         break;
      }

      case HB_ET_SEND:
      {
         /* Method calls — try to compute the receiver's class so the
            refinement keys on Class::Method instead of bare Method.
            When the receiver's class is unknown (Hungarian `o` only
            tells us OBJECT, not which class) we DON'T fall back to
            bare-name refinement: a free function with the same name
            as the method would otherwise have its slot types poisoned
            by the method's call-site args (e.g. method
            EasiCdS:PostLoyalty(aTakenBenefits, cBase64PDF) and free
            PostLoyalty(oTransaction, oPOSStatus) share the bare
            `PostLoyalty` key, so STRING args bleed into the OBJECT
            slots). Under-refining is safer than mis-refining. */
         const char * szMethod = pExpr->value.asMessage.szMessage;
         const char * szRecvType = NULL;
         const char * szRecvName = NULL;
         char szKey[ 256 ];
         const char * szLookup = NULL;

         /* ORM def-class member contract (W0028) — scan-phase
            surfacing of what would otherwise be a CS1061. */
         hb_astOrmMemberCheck( pExpr, pEnv, iLine );

         if( pExpr->value.asMessage.pObject )
         {
            PHB_EXPR pRecv = pExpr->value.asMessage.pObject;
            szRecvType = hb_astInferExprType( pRecv, pEnv );
            /* `Class():Method(...)` — the receiver is the class
               constructor call, which no return-type table knows (a
               CLASS is not a function row). The emitter resolves the
               shape already (hb_csSendRefKey); typing it here is what
               lets a constructor's own slots be refined from its
               `Dialog():New(oTransaction, oPOSStatus)` callers. */
            if( pRecv->ExprType == HB_ET_FUNCALL && pEnv->pRefTab &&
                pRecv->value.asFunCall.pFunName &&
                pRecv->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
                pRecv->value.asFunCall.pFunName->value.asSymbol.name &&
                ( ! szRecvType ||
                  ! hb_refTabIsClass( pEnv->pRefTab, szRecvType ) ) )
            {
               const char * szCanon = hb_refTabClassCanonName( pEnv->pRefTab,
                  pRecv->value.asFunCall.pFunName->value.asSymbol.name );
               if( szCanon )
                  szRecvType = szCanon;
            }
            /* Member-access receivers only (Self:member / obj:member):
               a class DATA slot's type routinely comes from nothing
               but its own name. Plain variable receivers stay out of
               this check — locals/params named after their class are
               the dominant easipos calling convention and usually ARE
               that class; skipping them lost legitimate refinement
               AND by-ref marking file-wide (904 → 1305 errors, 487
               of them CS1615 ref mismatches, when this guard was
               receiver-shape-agnostic). */
            if( pRecv->ExprType == HB_ET_SEND )
               szRecvName = pRecv->value.asMessage.szMessage;
         }

         /* A member whose class derives purely from its NAME
            (`o<ClassName>` — hb_astIsNameSeededClass) is a weak hint,
            not evidence. Refining through it misattributes call-site
            types: the CdS COM wrappers hold their ActiveX proxy in a
            member named after the wrapper class itself (EasiCdS's
            ::oEasiCdS), so the proxy's marshaling calls
            (`::oEasiCdS:NewTransaction(ToString(nClerkId), ...)`)
            were keyed onto the wrapper's OWN methods — spurious
            W0022s, wrongful downgrade-to-USUAL of every conflicting
            parameter, and stray by-ref marks from the proxy's @args.
            Under-refining is safer than mis-refining.

            The name-matches-class convention is the project's soft
            typing contract, though — so before discarding, check
            whether the call CONTRADICTS the claimed class: more args
            than the class method declares, or a scalar arg against a
            different-scalar slot (INTEGER and NUMERIC are one number,
            as in the reftab, DATE and TIMESTAMP one date). That shape
            means the member is almost certainly NOT an instance of the
            class its name claims (a COM proxy named after its wrapper)
            and the member should be renamed — W0025. */
         if( szRecvType && szRecvName &&
             hb_astIsNameSeededClass( szRecvName, szRecvType ) )
         {
            if( szMethod && pEnv->pRefTab )
            {
               char szProbe[ 256 ];
               int  nParams;
               hb_snprintf( szProbe, sizeof( szProbe ), "%s::%s__%s",
                            szRecvType, szRecvType, szMethod );
               nParams = hb_refTabParamCount( pEnv->pRefTab, szProbe );
               if( nParams > 0 )
               {
                  PHB_EXPR pParms = pExpr->value.asMessage.pParms;
                  PHB_EXPR pArg = NULL;
                  int  iArgs = 0, iPos = 0;
                  HB_BOOL fContradicts = HB_FALSE;
                  if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                                  pParms->ExprType == HB_ET_ARGLIST ||
                                  pParms->ExprType == HB_ET_MACROARGLIST ) )
                     pArg = pParms->value.asList.pExprList;
                  else
                     pArg = pParms;
                  for( ; pArg; pArg = pArg->pNext )
                  {
                     if( pArg->ExprType != HB_ET_NONE )
                     {
                        if( ! fContradicts && iPos < nParams )
                        {
                           const HB_REFPARAM * pP = hb_refTabParam(
                              pEnv->pRefTab, szProbe, iPos );
                           const char * szArgT =
                              hb_astInferExprType( pArg, pEnv );
                           if( pP && pP->szType && szArgT &&
                               hb_astIsScalarTag( pP->szType ) &&
                               hb_astIsScalarTag( szArgT ) &&
                               hb_stricmp( pP->szType, szArgT ) != 0 &&
                               ! hb_astHashFamilyMerge( pP->szType, szArgT ) &&
                               ! ( hb_stricmp( pP->szType, "TIMESTAMP" ) == 0 &&
                                   hb_stricmp( szArgT, "DATE" ) == 0 ) &&
                               ! ( hb_stricmp( pP->szType, "DATE" ) == 0 &&
                                   hb_stricmp( szArgT, "TIMESTAMP" ) == 0 ) &&
                               ! ( hb_stricmp( pP->szType, "NUMERIC" ) == 0 &&
                                   hb_stricmp( szArgT, "INTEGER" ) == 0 ) &&
                               ! ( hb_stricmp( pP->szType, "INTEGER" ) == 0 &&
                                   hb_stricmp( szArgT, "NUMERIC" ) == 0 ) )
                              fContradicts = HB_TRUE;
                        }
                        iArgs++;
                     }
                     iPos++;
                  }
                  if( iArgs > nParams )
                     fContradicts = HB_TRUE;
                  if( fContradicts &&
                      ! hb_astHungSeen( iLine, szRecvName ) )
                     fprintf( stderr,
                        "hbtranspiler: %s(%d): warning W0025  "
                        "member '%s' is name-typed as class %s but its "
                        "call to '%s' doesn't match %s:%s — receiver is "
                        "probably not a %s; rename the member\n",
                        pEnv->szFile ?
                           hb_strCollapsePath( pEnv->szFile ) : "?",
                        iLine, szRecvName, szRecvType, szMethod,
                        szRecvType, szMethod, szRecvType );
               }
            }
            szRecvType = NULL;
         }

         if( szRecvType && szMethod )
         {
            /* Reject the standard non-class type tags. Anything that
               survives is treated as a class name. */
            if( hb_stricmp( szRecvType, "USUAL"   ) != 0 &&
                hb_stricmp( szRecvType, "NUMERIC" ) != 0 &&
                hb_stricmp( szRecvType, "INTEGER" ) != 0 &&
                hb_stricmp( szRecvType, "STRING"  ) != 0 &&
                hb_stricmp( szRecvType, "LOGICAL" ) != 0 &&
                hb_stricmp( szRecvType, "DATE"    ) != 0 &&
                ! hb_astIsHashFamily( szRecvType )       &&
                hb_stricmp( szRecvType, "ARRAY"   ) != 0 &&
                hb_stricmp( szRecvType, "BLOCK"   ) != 0 &&
                strncmp( szRecvType, "BLOCK<", 6 ) != 0 &&
                hb_stricmp( szRecvType, "OBJECT"  ) != 0 )
            {
               /* Canonical method key `<Class>::<Class>__<Method>` —
                  the mangled member matches the definition scan's key
                  (hbreftab.c Pass 1), so refinement (by-ref marking,
                  type narrowing) lands on the method's own entry. */
               hb_snprintf( szKey, sizeof( szKey ), "%s::%s__%s",
                            szRecvType, szRecvType, szMethod );
               szLookup = szKey;
            }
         }

         if( szLookup )
            hb_astRefineArgList( szLookup, pExpr->value.asMessage.pParms,
                                 pEnv, iLine );
         else if( szMethod && pExpr->value.asMessage.pParms && hb_auditActive() )
            /* a method of any class could take these arguments */
            hb_auditCensus( "N-DYNSEND", pEnv->szFile, iLine, szMethod, "" );
         hb_astRefineExpr( pExpr->value.asMessage.pObject, pEnv, iLine );
         {
            PHB_EXPR pParms = pExpr->value.asMessage.pParms;
            if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                            pParms->ExprType == HB_ET_ARGLIST ) )
            {
               PHB_EXPR p = pParms->value.asList.pExprList;
               while( p )
               {
                  hb_astRefineExpr( p, pEnv, iLine );
                  p = p->pNext;
               }
            }
         }
         break;
      }

      case HB_ET_LIST:
      case HB_ET_ARGLIST:
      case HB_ET_MACROARGLIST:
      case HB_ET_ARRAY:
      case HB_ET_HASH:
      case HB_ET_IIF:
      {
         PHB_EXPR p = pExpr->value.asList.pExprList;
         while( p )
         {
            if( pExpr->ExprType == HB_ET_ARRAY )
               hb_astListEscape( p, iLine, "put into an array literal" );
            else if( pExpr->ExprType == HB_ET_HASH )
               hb_astListEscape( p, iLine, "put into a hash" );
            hb_astRefineExpr( p, pEnv, iLine );
            p = p->pNext;
         }
         break;
      }

      case HB_ET_CODEBLOCK:
      {
         PHB_EXPR p = pExpr->value.asCodeblock.pExprList;
         while( p )
         {
            hb_astRefineExpr( p, pEnv, iLine );
            p = p->pNext;
         }
         break;
      }

      case HB_ET_ARRAYAT:
         hb_astRefineExpr( pExpr->value.asList.pExprList, pEnv, iLine );
         hb_astRefineExpr( pExpr->value.asList.pIndex,    pEnv, iLine );
         break;

      case HB_ET_FUNREF:
         hb_astFunRefCheck( pExpr->value.asSymbol.name, pEnv->szFile, iLine );
         break;

      case HB_ET_VARREF:   /* @var: the callee may write anything into it */
         hb_astWidenOther( pExpr->value.asSymbol.name, iLine, "passed by @" );
         hb_astListOther( pExpr->value.asSymbol.name, iLine, "passed by @" );
         break;

      case HB_EO_ASSIGN:
      case HB_EO_PLUSEQ:
      case HB_EO_MINUSEQ:
      case HB_EO_MULTEQ:
      case HB_EO_DIVEQ:
      case HB_EO_MODEQ:
      case HB_EO_EXPEQ:
         /* Typed-field write checks (W0029/W0030/W0031) — scan-phase
            surfacing of CS0266/CS0037/CS0029 at ORM field writes. */
         hb_astOrmAssignCheck( pExpr, pEnv, iLine );
         /* WHOLE-IN-DECIMAL: a decimal field meeting a whole number */
         hb_astWholeDecimalAssign( pExpr, pEnv, iLine );
         /* DEC-FIELD-WRITE: every write to a field with decimals */
         hb_astDecFieldWrite( pExpr, pEnv, iLine );
         /* ORM-WIDEN: what an `n` variable is given */
         if( pExpr->value.asOperator.pLeft &&
             pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE )
            hb_astWidenWrite( pExpr->value.asOperator.pLeft->value.asSymbol.name,
                              pExpr->value.asOperator.pRight, pExpr->ExprType,
                              pEnv, iLine );
         /* what an `a` variable is given whole, or put into an element */
         if( pExpr->ExprType == HB_EO_ASSIGN && pExpr->value.asOperator.pLeft &&
             pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE )
            hb_astListWhole( pExpr->value.asOperator.pLeft->value.asSymbol.name,
                             pExpr->value.asOperator.pRight, pEnv, iLine );
         else if( pExpr->ExprType == HB_EO_ASSIGN && pExpr->value.asOperator.pLeft &&
                  pExpr->value.asOperator.pLeft->ExprType == HB_ET_ARRAYAT &&
                  pExpr->value.asOperator.pLeft->value.asList.pExprList &&
                  pExpr->value.asOperator.pLeft->value.asList.pExprList->ExprType == HB_ET_VARIABLE )
            hb_astListElem(
               pExpr->value.asOperator.pLeft->value.asList.pExprList->value.asSymbol.name,
               pExpr->value.asOperator.pRight, pEnv, iLine );
         /* an `a` variable given to an element, member or variable C#
            holds as dynamic */
         if( pExpr->ExprType == HB_EO_ASSIGN && pExpr->value.asOperator.pLeft &&
             pExpr->value.asOperator.pRight &&
             pExpr->value.asOperator.pRight->ExprType == HB_ET_VARIABLE &&
             hb_astListDynamic( hb_astInferExprType( pExpr->value.asOperator.pLeft, pEnv ) ) )
         {
            PHB_EXPR pTo = pExpr->value.asOperator.pLeft;
            char     szWhere[ 160 ];
            if( pTo->ExprType == HB_ET_ARRAYAT )
            {
               PHB_EXPR pBase = pTo->value.asList.pExprList;
               if( pBase && pBase->ExprType == HB_ET_VARIABLE )
                  hb_snprintf( szWhere, sizeof( szWhere ), "put into an element of %s",
                               pBase->value.asSymbol.name );
               else
                  hb_strncpy( szWhere, "put into an element", sizeof( szWhere ) - 1 );
            }
            else if( pTo->ExprType == HB_ET_SEND && pTo->value.asMessage.szMessage )
               hb_snprintf( szWhere, sizeof( szWhere ), "given to the member %s",
                            pTo->value.asMessage.szMessage );
            else if( pTo->ExprType == HB_ET_VARIABLE )
               hb_snprintf( szWhere, sizeof( szWhere ), "given to %s",
                            pTo->value.asSymbol.name );
            else
               szWhere[ 0 ] = '\0';
            if( szWhere[ 0 ] )
               hb_astListEscape( pExpr->value.asOperator.pRight, iLine, szWhere );
         }
         /* any typed list given to an element, member or variable C# holds
            as dynamic, or as a plain array */
         if( pExpr->ExprType == HB_EO_ASSIGN && pExpr->value.asOperator.pLeft &&
             pExpr->value.asOperator.pRight )
         {
            PHB_EXPR     pTo = pExpr->value.asOperator.pLeft;
            const char * szToType = hb_astInferExprType( pTo, pEnv );
            char         szTo[ 140 ];
            char         szWhere[ 192 ];
            if( pTo->ExprType == HB_ET_ARRAYAT && pTo->value.asList.pExprList &&
                pTo->value.asList.pExprList->ExprType == HB_ET_VARIABLE )
               hb_snprintf( szTo, sizeof( szTo ), "an element of %s",
                            pTo->value.asList.pExprList->value.asSymbol.name );
            else if( ( pTo->ExprType == HB_ET_ALIASVAR || pTo->ExprType == HB_ET_VARIABLE ) &&
                     hb_astTargetName( pTo ) )
            {
               /* a file static is its C# field's type, whatever this
                  routine gives it (the walk types it by that) */
               const char * szName = hb_astTargetName( pTo );
               const char * szField = hb_astFileStaticFieldType( szName, pEnv->pRefTab );
               hb_strncpy( szTo, szName, sizeof( szTo ) - 1 );
               if( szField )
                  szToType = szField;
            }
            else
               hb_astValueLabel( pTo, szTo, sizeof( szTo ) );
            hb_snprintf( szWhere, sizeof( szWhere ), "assigned to %s", szTo );
            hb_astEscapeCheckExpr( szToType, pTo->ExprType == HB_ET_ARRAYAT,
                                   pExpr->value.asOperator.pRight, pEnv, iLine, szWhere );
         }
         /* MEMBER-TYPE evidence, both directions:
              ::member  := oOrm:field   (member takes the field's type)
              oOrm:field := ::member    (member feeds a typed field) */
         hb_astMemberTypeEvidence( pExpr->value.asOperator.pLeft,
            hb_astOrmFieldCs( pExpr->value.asOperator.pRight, pEnv ),
            "assign-from-field", pEnv, iLine );
         hb_astMemberTypeEvidence( pExpr->value.asOperator.pRight,
            hb_astOrmFieldCs( pExpr->value.asOperator.pLeft, pEnv ),
            "feeds-field", pEnv, iLine );
         /* A /= %= ^= on a member is division involvement no matter
            what the RHS is. */
         if( pExpr->ExprType == HB_EO_DIVEQ ||
             pExpr->ExprType == HB_EO_MODEQ ||
             pExpr->ExprType == HB_EO_EXPEQ )
            hb_astMemberDivEvidence( pExpr->value.asOperator.pLeft,
                                     pEnv, iLine, "compound /= %= ^=" );
         hb_astRefineExpr( pExpr->value.asOperator.pLeft,  pEnv, iLine );
         hb_astRefineExpr( pExpr->value.asOperator.pRight, pEnv, iLine );
         break;

      case HB_EO_EQUAL:
      case HB_EO_EQ:
      case HB_EO_NE:
      case HB_EO_LT:
      case HB_EO_GT:
      case HB_EO_LE:
      case HB_EO_GE:
         /* EXACT-BLANKS: a string comparison SET EXACT can change */
         hb_astExactBlanks( pExpr, pEnv, iLine );
         /* MEMBER-TYPE evidence from comparisons — `oPlu:nNo ==
            ::nSalePluNo` ties the member to the field's type just as
            firmly as an assignment. */
         hb_astMemberTypeEvidence( pExpr->value.asOperator.pLeft,
            hb_astOrmFieldCs( pExpr->value.asOperator.pRight, pEnv ),
            "compare", pEnv, iLine );
         hb_astMemberTypeEvidence( pExpr->value.asOperator.pRight,
            hb_astOrmFieldCs( pExpr->value.asOperator.pLeft, pEnv ),
            "compare", pEnv, iLine );
         hb_astRefineExpr( pExpr->value.asOperator.pLeft,  pEnv, iLine );
         hb_astRefineExpr( pExpr->value.asOperator.pRight, pEnv, iLine );
         break;

      /* Division READS no longer block int/long annotation — the
         emitter forces decimal division when both operands are C#-
         integral. Only the fractional compound WRITES (the /= %= ^=
         case in the assignment handling above) still emit MEMBER-DIV. */

      case HB_EO_MINUS:
      {
         /* W0052: a date less a value of no known type, or such a value
            less a date. Harbour decides when the line runs: a date less
            a date is a number of days, a date less a number a date. C#
            must be told: the emitter writes `d.AddDays( -(int) x )` for
            the first and a plain `-` for the second, and when the value
            is a date after all either fails as the line runs
            (PopulateLicense(): date() less an element of an untyped
            array). The scan's last pass decides, with a reftab, when
            every function's return is known. */
         const char * szLeft  = hb_astInferExprType( pExpr->value.asOperator.pLeft, pEnv );
         const char * szRight = hb_astInferExprType( pExpr->value.asOperator.pRight, pEnv );
         HB_BOOL fLDate = szLeft  && hb_stricmp( szLeft,  "DATE" ) == 0;
         HB_BOOL fRDate = szRight && hb_stricmp( szRight, "DATE" ) == 0;

         if( pEnv->pRefTab &&
             ( ( fLDate && hb_astListDynamic( szRight ) ) ||
               ( fRDate && hb_astListDynamic( szLeft ) ) ) )
            hb_astDeclWarn( "W0052", pEnv->szFile, iLine, fLDate ? "date-" : "-date",
                            fLDate
                            ? "a date less a value of no known type: C# takes it for "
                              "a number of days and fails when it is a date - hold "
                              "the value in a typed local (dX, iX) first"
                            : "a value of no known type less a date: C# has no '-' "
                              "for it unless it is a date - hold the value in a "
                              "typed local (dX) first" );
         hb_astRefineExpr( pExpr->value.asOperator.pLeft,  pEnv, iLine );
         hb_astRefineExpr( pExpr->value.asOperator.pRight, pEnv, iLine );
         break;
      }

      default:
         if( pExpr->ExprType >= HB_EO_POSTINC )
         {
            hb_astRefineExpr( pExpr->value.asOperator.pLeft,  pEnv, iLine );
            hb_astRefineExpr( pExpr->value.asOperator.pRight, pEnv, iLine );
         }
         break;
   }
}

/*
 * Run type propagation on a function's AST body.
 *
 * Pass 1: Seed the type environment from LOCAL/STATIC declarations
 * Pass 2: Walk expression statements and infer types for USUAL variables
 * Pass 3: Update LOCAL/STATIC AST nodes with propagated types
 * Pass 4: Infer function return type from RETURN statements
 * Pass 5: Refine callee parameter types from the types we see at call
 *         sites in this body (requires pRefTab to be non-NULL).
 *
 * Returns the inferred return type string, or NULL if it can't be determined.
 */
/* Emit W0024 when an assignment's RHS conflicts with the lvalue's
   Hungarian prefix. The LHS type comes from the prefix alone (the strict
   contract — "if you spelled it `nFoo` you committed to numeric"); the
   env is consulted only for the RHS, where inference may have refined it
   via the initializer / function returns / operator types. `x` and
   unprefixed names yield USUAL and are skipped, as does OBJECT on either
   side (a generic-object lvalue can legitimately be assigned a specific
   class, etc.). Non-halting — codegen continues. */
/* Dedup table for W0024 — hb_astPropagate runs during both the scan and
   the emit, so without this each conflict would fire twice. One process
   per .prg, so a small per-process table is plenty. */
#define HB_HUNG_DEDUP 1024
static struct { int iLine; char szName[ 64 ]; } s_aHungWarned[ HB_HUNG_DEDUP ];
static int s_iHungWarned = 0;

static HB_BOOL hb_astHungSeen( int iLine, const char * szName )
{
   int i;
   if( ! szName )
      return HB_TRUE;
   for( i = 0; i < s_iHungWarned; i++ )
      if( s_aHungWarned[ i ].iLine == iLine &&
          strcmp( s_aHungWarned[ i ].szName, szName ) == 0 )
         return HB_TRUE;
   if( s_iHungWarned < HB_HUNG_DEDUP )
   {
      s_aHungWarned[ s_iHungWarned ].iLine = iLine;
      hb_strncpy( s_aHungWarned[ s_iHungWarned ].szName, szName,
                  sizeof( s_aHungWarned[ s_iHungWarned ].szName ) - 1 );
      s_iHungWarned++;
   }
   return HB_FALSE;
}

/* HASH-ANY (audit only): a variable that is a hash by its name or its
   declaration, given a value of no known type. C# holds the variable as a
   dictionary and converts the value at run time: a shape in it (a class,
   a hash only to Harbour) throws there and nowhere sooner. EasiWinLink's
   held states came out of a plain array into `hcState` so. szRhs is the
   value's type as far as the scan knows it, szFrom what the value is. A
   hash by construction (a literal, hb_jsonDecode(), hb_HClone(), hb_Hash())
   is no row. */
static void hb_astAuditHashAny( const char * szName, const char * szRhs, PHB_EXPR pRHS,
                                const char * szFrom, HB_TYPEENV * pEnv,
                                const char * szFile, int iLine )
{
   const char * szLhs;
   char szSym[ 320 ];
   char szMsg[ 360 ];

   if( ! hb_auditActive() || ! szName )
      return;
   if( szRhs && hb_stricmp( szRhs, "USUAL" ) != 0 )
      return;
   szLhs = hb_typeEnvIsDeclared( pEnv, szName ) ? hb_typeEnvGet( pEnv, szName ) :
           hb_astInferType( szName, NULL );
   if( ! szLhs || ! hb_astIsHashFamily( szLhs ) )
      return;
   if( pRHS )
   {
      if( pRHS->ExprType == HB_ET_NIL || pRHS->ExprType == HB_ET_HASH )
         return;
      if( pRHS->ExprType == HB_ET_FUNCALL && pRHS->value.asFunCall.pFunName &&
          pRHS->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
      {
         const char * szFunc = pRHS->value.asFunCall.pFunName->value.asSymbol.name;
         if( hb_stricmp( szFunc, "HB_JSONDECODE" ) == 0 || hb_stricmp( szFunc, "HB_HCLONE" ) == 0 ||
             hb_stricmp( szFunc, "HB_HASH" ) == 0 )
            return;
      }
   }
   hb_snprintf( szSym, sizeof( szSym ), "%s:%s", pEnv->szFuncKey, szName );
   hb_snprintf( szMsg, sizeof( szMsg ), "%s, a hash by its %s, is given %s, of no known type: "
                "a shape in it throws at run time", szName,
                hb_typeEnvIsDeclared( pEnv, szName ) ? "declaration" : "name", szFrom );
   hb_auditEmit( "HASH-ANY", szFile, iLine, szSym, szMsg,
                 "type where the value comes from, or declare the variable AS SHAPE if it "
                 "holds one" );
}

/* NARROW-ASSIGN: a decimal the scan cannot prove whole, written into an `i`
   name. The emitter casts it (long), and a fraction it holds is lost
   without a word from C#. */
static void hb_astAuditNarrowAssign( const char * szName, PHB_EXPR pRHS,
                                     HB_TYPEENV * pEnv, const char * szFile,
                                     int iLine )
{
   const char * szRhs;

   if( ! hb_auditActive() || ! szName || ! pRHS || ! hb_astIsIntegerName( szName ) )
      return;
   szRhs = hb_astInferExprType( pRHS, pEnv );
   if( ! szRhs || hb_stricmp( szRhs, "NUMERIC" ) != 0 || hb_astIsWholeByValue( pRHS, pEnv ) )
      return;
   hb_auditEmit( "NARROW-ASSIGN", szFile, iLine, szName,
                 "a decimal written into a whole-number name, cast (long)",
                 "make the value whole (IntVal(), Int(), an i name), or the name n" );
}

static void hb_astCheckOneAssign( const char * szName, PHB_EXPR pRHS,
                                  HB_TYPEENV * pEnv, const char * szFile,
                                  int iLine )
{
   const char * szLhs;
   const char * szRhs;

   if( ! szName || ! pRHS )
      return;
   hb_astAuditNarrowAssign( szName, pRHS, pEnv, szFile, iLine );
   if( hb_auditActive() )
   {
      char szLabel[ 140 ];
      hb_astValueLabel( pRHS, szLabel, sizeof( szLabel ) );
      hb_astAuditHashAny( szName, hb_astInferExprType( pRHS, pEnv ), pRHS, szLabel,
                          pEnv, szFile, iLine );
   }
   /* A declared variable's contract is its declaration, not its prefix:
      what is assigned must be what it declares (W0041). */
   if( hb_typeEnvIsDeclared( pEnv, szName ) )
   {
      char szWhat[ 160 ];
      hb_snprintf( szWhat, sizeof( szWhat ), "assigning %%s to '%s'", szName );
      hb_astDeclCheckExpr( hb_typeEnvGet( pEnv, szName ), pRHS, pEnv,
                           szFile, iLine, szName, szWhat );
      return;
   }
   szLhs = hb_astInferType( szName, NULL );    /* prefix only */
   szRhs = hb_astInferExprType( pRHS, pEnv );
   if( ! szLhs || ! szRhs )
      return;
   if( hb_stricmp( szLhs, "USUAL" ) == 0 ||
       hb_stricmp( szLhs, "OBJECT" ) == 0 )
      return;
   /* A class derived from the variable's own name (`o<ClassName>`) is
      a weak hint, not a declaration — assigning a subclass or factory
      result to it is normal, and the reftab records no INHERIT edges
      to tell relatives apart. Treat it like the OBJECT it replaced. */
   if( hb_astIsNameSeededClass( szName, szLhs ) )
      return;
   if( hb_stricmp( szRhs, "USUAL" ) == 0 ||
       hb_stricmp( szRhs, "OBJECT" ) == 0 )
      return;
   if( hb_stricmp( szLhs, szRhs ) == 0 )
      return;
   /* an `a` name commits to an array: a declared one (ARRAY<T>, FIXED<T>)
      is one, and so is a record (plan C12); a class the reftab does not
      know yet (another file's record on a cold scan's first pass) may be
      one, and the pass that knows it decides */
   if( hb_astIsArrayType( szLhs ) &&
       ( hb_astIsArrayType( szRhs ) || hb_astIsRecordType( s_pPropRefTab, szRhs ) ||
         ( hb_astIsClassType( szRhs ) && s_pPropRefTab &&
           ! hb_refTabIsClass( s_pPropRefTab, szRhs ) &&
           ! hb_fieldTypesModelCanon( szRhs ) ) ) )
      return;
   /* `h<X>` commits to hash-ness only — a key-typed HASHC/HASHN RHS
      against the prefix's plain HASH is agreement, not a W0024. Same
      for the numeric family: INTEGER is a refinement of NUMERIC. */
   if( hb_astHashFamilyMerge( szLhs, szRhs ) )
      return;
   /* a shape is a hash to Harbour and to the name */
   if( hb_astIsHashFamily( szLhs ) &&
       ( strcmp( szRhs, "HbShape" ) == 0 || hb_astIsShapeType( s_pPropRefTab, szRhs ) ) )
      return;
   /* An `i` name promises a whole number, and the emitter's (long) cast
      would drop what Harbour keeps: a division, a power or a literal
      with decimals may hold a fraction, so the source says Int() (or
      Round()) where it means one. Any other number is taken at its word. */
   if( hb_stricmp( szLhs, "INTEGER" ) == 0 && hb_astMayHoldFraction( pRHS ) )
   {
      if( ! hb_astHungSeen( iLine, szName ) )
         fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0024  "
                  "assigning a value that may hold a fraction to '%s' "
                  "contradicts its Hungarian-prefix type INTEGER\n",
                  hb_strCollapsePath( szFile ? szFile : "?" ),
                  iLine, szName );
      return;
   }
   if( ( hb_stricmp( szLhs, "NUMERIC" ) == 0 ||
         hb_stricmp( szLhs, "INTEGER" ) == 0 ) &&
       ( hb_stricmp( szRhs, "NUMERIC" ) == 0 ||
         hb_stricmp( szRhs, "INTEGER" ) == 0 ) )
      return;
   if( hb_astHungSeen( iLine, szName ) )
      return;
   fprintf( stderr,
            "hbtranspiler: %s(%d): warning W0024  "
            "assigning %s to '%s' contradicts its Hungarian-prefix type %s\n",
            hb_strCollapsePath( szFile ? szFile : "?" ),
            iLine, szRhs, szName, szLhs );
}

/* The compound assignments into an `i` name: `/=` and `^=` may leave a
   fraction whatever the right side (7 / 2), the others only when the
   right side may hold one (`iX *= 1.5`). C#'s `long /= long` is integer
   division, so without this `iX /= 2` would truncate where Harbour keeps
   the half. */
static void hb_astCheckIntegerCompound( PHB_EXPR pExpr, HB_TYPEENV * pEnv,
                                        const char * szFile, int iLine )
{
   /* spelt in the order of the HB_EO_PLUSEQ .. HB_EO_EXPEQ enum */
   static const char * s_szOp[] = { "+=", "-=", "*=", "/=", "%=", "^=" };
   const char * szName = pExpr->value.asOperator.pLeft->value.asSymbol.name;
   HB_BOOL fDivides = pExpr->ExprType == HB_EO_DIVEQ ||
                      pExpr->ExprType == HB_EO_EXPEQ;

   if( ! hb_astIsIntegerName( szName ) )
      return;
   hb_astAuditNarrowAssign( szName, pExpr->value.asOperator.pRight, pEnv, szFile, iLine );
   if( ! fDivides && ! hb_astMayHoldFraction( pExpr->value.asOperator.pRight ) )
      return;
   if( hb_astHungSeen( iLine, szName ) )
      return;
   fprintf( stderr,
            "hbtranspiler: %s(%d): warning W0024  "
            "'%s' may leave a fraction in '%s', which contradicts its "
            "Hungarian-prefix type INTEGER\n",
            hb_strCollapsePath( szFile ? szFile : "?" ), iLine,
            s_szOp[ pExpr->ExprType - HB_EO_PLUSEQ ], szName );
}

/* W0041 for x put into an element of pArr, a declared array (ARRAY<T>,
   FIXED<T>) or a record: by `pArr[ i ] := x` (pIdx the subscript, a
   record's field when it is a constant) or `AAdd( pArr, x )`. */
static void hb_astCheckElemWrite( PHB_EXPR pArr, PHB_EXPR pIdx, PHB_EXPR pVal,
                                  HB_TYPEENV * pEnv, const char * szFile,
                                  int iLine )
{
   const char * szArr;
   const char * szElem;
   const char * szName = NULL;
   char szWhat[ 160 ];

   if( ! pArr || ! pVal )
      return;
   szArr = hb_astInferExprType( pArr, pEnv );
   if( pArr->ExprType == HB_ET_VARIABLE )
      szName = pArr->value.asSymbol.name;
   else if( pArr->ExprType == HB_ET_SEND )
      szName = pArr->value.asMessage.szMessage;
   if( pEnv && hb_astIsRecordType( pEnv->pRefTab, szArr ) )
   {
      long l = hb_astConstIndex( pIdx );
      const char * szField = l > 0 ?
         hb_astRecordFieldName( pEnv->pRefTab, szArr, ( int ) l ) : NULL;
      szElem = l > 0 ? hb_astRecordFieldType( pEnv->pRefTab, szArr, ( int ) l ) : NULL;
      if( ! szElem )
         return;
      hb_snprintf( szWhat, sizeof( szWhat ), "putting %%s into '%s' of '%s'",
                   szField ? szField : "?", szName ? szName : szArr );
      hb_astDeclCheckExpr( szElem, pVal, pEnv, szFile, iLine, szName, szWhat );
      return;
   }
   if( pEnv && hb_astIsShapeType( pEnv->pRefTab, szArr ) )
   {
      int iPos = hb_astShapeIndexPos( pEnv->pRefTab, szArr, pIdx );
      const char * szKey = iPos ? hb_astRecordFieldName( pEnv->pRefTab, szArr, iPos ) : NULL;
      szElem = iPos ? hb_astRecordFieldType( pEnv->pRefTab, szArr, iPos ) : NULL;
      if( iPos && pVal->ExprType == HB_ET_NIL &&
          hb_astShapeKeyOptional( pEnv->pRefTab, szArr, iPos ) )
      {
         char szMsg[ 256 ];
         hb_snprintf( szMsg, sizeof( szMsg ),
                      "NIL for \"%s\", an OPTIONAL key of '%s': a key with no value is left out",
                      szKey ? szKey : "?", szName ? szName : szArr );
         hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
         return;
      }
      if( ! szElem )
         return;
      if( hb_stricmp( szElem, "INTEGER" ) == 0 && ! hb_astIsWholeValue( pVal, pEnv ) )
      {
         const char * szT = hb_astInferExprType( pVal, pEnv );
         if( szT && hb_stricmp( szT, "NUMERIC" ) == 0 )
         {
            char szMsg[ 256 ];
            hb_snprintf( szMsg, sizeof( szMsg ),
                         "putting NUMERIC, a decimal, into \"%s\" of '%s', a whole number",
                         szKey ? szKey : "?", szName ? szName : szArr );
            hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
            return;
         }
      }
      hb_snprintf( szWhat, sizeof( szWhat ), "putting %%s into \"%s\" of '%s'",
                   szKey ? szKey : "?", szName ? szName : szArr );
      hb_astDeclCheckExpr( szElem, pVal, pEnv, szFile, iLine, szName, szWhat );
      return;
   }
   szElem = hb_astArrayElemType( szArr );
   if( ! szElem )
      szElem = hb_astHashValueType( szArr );   /* `h[ k ] := x` into a typed hash */
   if( ! szElem )
      return;
   /* a List<long> takes a long, where Harbour's numbers agree: a decimal
      throws in AAdd(), whose C# binds at run time (a literal with no
      fraction is an int, which goes in) */
   if( hb_astIsWholeList( szArr ) && ! hb_astIsWholeValue( pVal, pEnv ) )
   {
      const char * szT = hb_astInferExprType( pVal, pEnv );
      if( szT && hb_stricmp( szT, "NUMERIC" ) == 0 )
      {
         char szMsg[ 256 ];
         hb_snprintf( szMsg, sizeof( szMsg ), "putting NUMERIC, a decimal, into '%s', a List<long>",
                      szName ? szName : "an array" );
         hb_astDeclWarn( "W0041", szFile, iLine, szName, szMsg );
         return;
      }
   }
   hb_snprintf( szWhat, sizeof( szWhat ), "putting %%s into '%s'",
                szName ? szName : "an array" );
   hb_astDeclCheckExpr( szElem, pVal, pEnv, szFile, iLine, szName, szWhat );
}

/* A call that may leave NIL in its array: ASize() (growing it), ADel()
   and AIns(), hb_ADel() without lAutoSize .T., hb_AIns() without a value
   and lAutoSize .T. */
static HB_BOOL hb_astPadsNil( const char * szFunc, PHB_EXPR pArr )
{
   PHB_EXPR pArg = pArr;
   int      n = 0;
   PHB_EXPR aArgs[ 4 ] = { NULL, NULL, NULL, NULL };

   for( ; pArg && n < 4; pArg = pArg->pNext )
      aArgs[ n++ ] = pArg;
   if( hb_stricmp( szFunc, "ASIZE" ) == 0 || hb_stricmp( szFunc, "ADEL" ) == 0 ||
       hb_stricmp( szFunc, "AINS" ) == 0 )
      return HB_TRUE;
   if( hb_stricmp( szFunc, "HB_ADEL" ) == 0 )
      return ! ( aArgs[ 2 ] && aArgs[ 2 ]->ExprType == HB_ET_LOGICAL &&
                 aArgs[ 2 ]->value.asLogical );
   if( hb_stricmp( szFunc, "HB_AINS" ) == 0 )
      return ! ( aArgs[ 2 ] && aArgs[ 2 ]->ExprType != HB_ET_NIL &&
                 aArgs[ 3 ] && aArgs[ 3 ]->ExprType == HB_ET_LOGICAL &&
                 aArgs[ 3 ]->value.asLogical );
   return HB_FALSE;
}

/* AAdd(), ASize(), hb_ADel() and hb_AIns(): the functions that change an
   array's length, which a FIXED array has not got (W0041) */
static HB_BOOL hb_astChangesArraySize( const char * szFunc )
{
   return szFunc && ( hb_stricmp( szFunc, "AADD" ) == 0 ||
                      hb_stricmp( szFunc, "ASIZE" ) == 0 ||
                      hb_stricmp( szFunc, "HB_ADEL" ) == 0 ||
                      hb_stricmp( szFunc, "HB_AINS" ) == 0 );
}

static void hb_astCheckHungarianMismatch( PHB_AST_NODE pBlock,
                                          HB_TYPEENV * pEnv,
                                          const char * szFile )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock || pBlock->type != HB_AST_BLOCK )
      return;
   pStmt = pBlock->value.asBlock.pFirst;
   while( pStmt )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            if( pStmt->value.asExprStmt.pExpr )
            {
               PHB_EXPR pExpr = pStmt->value.asExprStmt.pExpr;
               if( pExpr->ExprType == HB_EO_ASSIGN &&
                   pExpr->value.asOperator.pLeft &&
                   pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE )
               {
                  hb_astCheckOneAssign(
                     pExpr->value.asOperator.pLeft->value.asSymbol.name,
                     pExpr->value.asOperator.pRight,
                     pEnv, szFile, pStmt->iLine );
               }
               /* `a[ i ] := x` into a declared array or a record (W0041) */
               else if( pExpr->ExprType == HB_EO_ASSIGN &&
                        pExpr->value.asOperator.pLeft &&
                        pExpr->value.asOperator.pLeft->ExprType == HB_ET_ARRAYAT )
                  hb_astCheckElemWrite(
                     pExpr->value.asOperator.pLeft->value.asList.pExprList,
                     pExpr->value.asOperator.pLeft->value.asList.pIndex,
                     pExpr->value.asOperator.pRight, pEnv, szFile, pStmt->iLine );
               /* `AAdd( a, x )` into a declared array (W0041); a FIXED
                  array's length is not changed (AAdd, ASize, hb_ADel,
                  hb_AIns: W0041) */
               else if( pExpr->ExprType == HB_ET_FUNCALL &&
                        pExpr->value.asFunCall.pFunName &&
                        pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
                        ( hb_astChangesArraySize(
                             pExpr->value.asFunCall.pFunName->value.asSymbol.name ) ||
                          hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "ADEL" ) == 0 ||
                          hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "AINS" ) == 0 ) )
               {
                  const char * szFn = pExpr->value.asFunCall.pFunName->value.asSymbol.name;
                  PHB_EXPR pParms = pExpr->value.asFunCall.pParms;
                  PHB_EXPR pArr = ( pParms && ( pParms->ExprType == HB_ET_LIST ||
                                                pParms->ExprType == HB_ET_ARGLIST ) ) ?
                                  pParms->value.asList.pExprList : pParms;
                  const char * szArrT = pArr ? hb_astInferExprType( pArr, pEnv ) : NULL;
                  /* NIL left in a List<long> or List<decimal> (W0041): it
                     cannot hold one */
                  if( pArr && hb_astIsValueList( szArrT ) && hb_astPadsNil( szFn, pArr ) )
                  {
                     const char * szArrName = pArr->ExprType == HB_ET_VARIABLE ?
                        pArr->value.asSymbol.name : pArr->ExprType == HB_ET_SEND ?
                        pArr->value.asMessage.szMessage : "an array";
                     char szMsg[ 256 ];
                     hb_snprintf( szMsg, sizeof( szMsg ),
                                  "%s() may leave NIL in '%s', a %s, which cannot hold it",
                                  szFn, szArrName, hb_astValueListCs( szArrT ) );
                     hb_astDeclWarn( "W0041", szFile, pStmt->iLine, szArrName, szMsg );
                  }
                  else if( pArr && hb_astIsFixedType( szArrT ) &&
                           hb_astChangesArraySize( szFn ) )
                  {
                     const char * szArrName = pArr->ExprType == HB_ET_VARIABLE ?
                        pArr->value.asSymbol.name : "an array";
                     char szMsg[ 256 ];
                     hb_snprintf( szMsg, sizeof( szMsg ),
                                  "%s() changes the length of '%s', declared FIXED",
                                  szFn, szArrName );
                     hb_astDeclWarn( "W0041", szFile, pStmt->iLine, szArrName, szMsg );
                  }
                  else if( pArr && pArr->pNext && hb_stricmp( szFn, "AADD" ) == 0 )
                     hb_astCheckElemWrite( pArr, NULL, pArr->pNext, pEnv, szFile,
                                           pStmt->iLine );
               }
               else if( pExpr->ExprType >= HB_EO_PLUSEQ &&
                        pExpr->ExprType <= HB_EO_EXPEQ &&
                        pExpr->value.asOperator.pLeft &&
                        pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE )
                  hb_astCheckIntegerCompound( pExpr, pEnv, szFile, pStmt->iLine );
            }
            break;
         case HB_AST_FOR:
            if( pStmt->value.asFor.szVar && pStmt->value.asFor.pStart )
               hb_astCheckOneAssign( pStmt->value.asFor.szVar,
                                     pStmt->value.asFor.pStart,
                                     pEnv, szFile, pStmt->iLine );
            /* a STEP that may hold a fraction leaves one in the counter */
            if( pStmt->value.asFor.szVar &&
                hb_astIsIntegerName( pStmt->value.asFor.szVar ) &&
                hb_astMayHoldFraction( pStmt->value.asFor.pStep ) &&
                ! hb_astHungSeen( pStmt->iLine, pStmt->value.asFor.szVar ) )
               fprintf( stderr,
                        "hbtranspiler: %s(%d): warning W0024  "
                        "a FOR STEP that may hold a fraction for '%s' "
                        "contradicts its Hungarian-prefix type INTEGER\n",
                        hb_strCollapsePath( szFile ? szFile : "?" ),
                        pStmt->iLine, pStmt->value.asFor.szVar );
            hb_astCheckHungarianMismatch( pStmt->value.asFor.pBody, pEnv, szFile );
            break;
         case HB_AST_FOREACH:
            /* one variable over one collection: what the collection's
               elements are, as far as the scan knows, is what it is given */
            if( hb_auditActive() )
            {
               PHB_EXPR pVar = pStmt->value.asForEach.pVar;
               PHB_EXPR pEnum = pStmt->value.asForEach.pEnum;
               while( pVar && ( pVar->ExprType == HB_ET_LIST || pVar->ExprType == HB_ET_ARGLIST ) &&
                      pVar->value.asList.pExprList && ! pVar->value.asList.pExprList->pNext )
                  pVar = pVar->value.asList.pExprList;
               while( pEnum && ( pEnum->ExprType == HB_ET_LIST || pEnum->ExprType == HB_ET_ARGLIST ) &&
                      pEnum->value.asList.pExprList && ! pEnum->value.asList.pExprList->pNext )
                  pEnum = pEnum->value.asList.pExprList;
               /* the variable is a reference there */
               if( pVar && ( pVar->ExprType == HB_ET_VARIABLE || pVar->ExprType == HB_ET_VARREF ) &&
                   pEnum && pEnum->ExprType != HB_ET_LIST && pEnum->ExprType != HB_ET_ARGLIST )
               {
               const char * szColl = hb_astInferExprType( pEnum, pEnv );
               const char * szElem = ! szColl ? NULL :
                                     hb_astIsTypedList( szColl ) ? hb_astArrayElemType( szColl ) :
                                     hb_astIsHashFamily( szColl ) ? hb_astHashValueType( szColl ) : NULL;
               char szLabel[ 140 ];
               char szFrom[ 180 ];
               hb_astValueLabel( pEnum, szLabel, sizeof( szLabel ) );
               hb_snprintf( szFrom, sizeof( szFrom ), "each element of %s", szLabel );
               hb_astAuditHashAny( pVar->value.asSymbol.name, szElem, NULL,
                                   szFrom, pEnv, szFile, pStmt->iLine );
               }
            }
            hb_astCheckHungarianMismatch( pStmt->value.asForEach.pBody, pEnv, szFile );
            break;
         case HB_AST_DOWHILE:
            hb_astCheckHungarianMismatch( pStmt->value.asWhile.pBody, pEnv, szFile );
            break;
         case HB_AST_IF:
            hb_astCheckHungarianMismatch( pStmt->value.asIf.pThen, pEnv, szFile );
            {
               PHB_AST_NODE pElseIf = pStmt->value.asIf.pElseIfs;
               while( pElseIf )
               {
                  hb_astCheckHungarianMismatch( pElseIf->value.asElseIf.pBody,
                                                pEnv, szFile );
                  pElseIf = pElseIf->pNext;
               }
            }
            hb_astCheckHungarianMismatch( pStmt->value.asIf.pElse, pEnv, szFile );
            break;
         case HB_AST_DOCASE:
            {
               PHB_AST_NODE pCase = pStmt->value.asDoCase.pCases;
               while( pCase )
               {
                  hb_astCheckHungarianMismatch( pCase->value.asCase.pBody,
                                                pEnv, szFile );
                  pCase = pCase->pNext;
               }
            }
            break;
         case HB_AST_WITHOBJECT:
            hb_astCheckHungarianMismatch( pStmt->value.asWithObj.pBody,
                                          pEnv, szFile );
            break;
         default:
            break;
      }
      pStmt = pStmt->pNext;
   }
}

/* W0041 after inference (Pass 2). Pass 1.5 checks the writes into an
   array against its declaration, before inference: it cannot see an
   undeclared `a` local the scan makes a record, a FIXED array or a typed
   list from what it is given (a StrToArr() result). Its C# is
   that type all the same, so an element of another type put into it, or a
   call that may leave NIL in a List<long>, is a build error where the
   write is bound early and a run-time failure where it is late (AAdd()).
   Statement-level writes, as Pass 1.5's. */
static void hb_astCheckInferredWrites( PHB_AST_NODE pBlock, HB_TYPEENV * pEnv,
                                       const char * szFile )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock || pBlock->type != HB_AST_BLOCK )
      return;
   for( pStmt = pBlock->value.asBlock.pFirst; pStmt; pStmt = pStmt->pNext )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
         {
            PHB_EXPR     pExpr = pStmt->value.asExprStmt.pExpr;
            PHB_EXPR     pArr = NULL;
            PHB_EXPR     pIdx = NULL;
            PHB_EXPR     pVal = NULL;
            const char * szFn = NULL;
            HB_TYPEENV_ENTRY * pEntry;

            if( ! pExpr )
               break;
            if( pExpr->ExprType == HB_EO_ASSIGN && pExpr->value.asOperator.pLeft &&
                pExpr->value.asOperator.pLeft->ExprType == HB_ET_ARRAYAT )
            {
               pArr = pExpr->value.asOperator.pLeft->value.asList.pExprList;
               pIdx = pExpr->value.asOperator.pLeft->value.asList.pIndex;
               pVal = pExpr->value.asOperator.pRight;
            }
            else if( pExpr->ExprType == HB_ET_FUNCALL && pExpr->value.asFunCall.pFunName &&
                     pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
            {
               PHB_EXPR pParms = pExpr->value.asFunCall.pParms;
               szFn = pExpr->value.asFunCall.pFunName->value.asSymbol.name;
               pArr = ( pParms && ( pParms->ExprType == HB_ET_LIST ||
                                    pParms->ExprType == HB_ET_ARGLIST ) ) ?
                      pParms->value.asList.pExprList : pParms;
               if( pArr && szFn && hb_stricmp( szFn, "AADD" ) == 0 )
                  pVal = pArr->pNext;
            }
            if( ! pArr || pArr->ExprType != HB_ET_VARIABLE ||
                ! ( pEntry = hb_typeEnvEntry( pEnv, pArr->value.asSymbol.name ) ) ||
                pEntry->fDeclared || ! pEntry->szType ||
                ! ( hb_astIsTypedStorage( pEntry->szType ) ||
                    hb_astIsRecordType( pEnv->pRefTab, pEntry->szType ) ) )
               break;
            if( pVal )
               hb_astCheckElemWrite( pArr, pIdx, pVal, pEnv, szFile, pStmt->iLine );
            else if( szFn && hb_astIsValueList( pEntry->szType ) && hb_astPadsNil( szFn, pArr ) )
            {
               char szMsg[ 256 ];
               hb_snprintf( szMsg, sizeof( szMsg ),
                            "%s() may leave NIL in '%s', a %s, which cannot hold it",
                            szFn, pArr->value.asSymbol.name,
                            hb_astValueListCs( pEntry->szType ) );
               hb_astDeclWarn( "W0041", szFile, pStmt->iLine, pArr->value.asSymbol.name, szMsg );
            }
            break;
         }
         case HB_AST_FOR:
            hb_astCheckInferredWrites( pStmt->value.asFor.pBody, pEnv, szFile );
            break;
         case HB_AST_FOREACH:
            hb_astCheckInferredWrites( pStmt->value.asForEach.pBody, pEnv, szFile );
            break;
         case HB_AST_DOWHILE:
            hb_astCheckInferredWrites( pStmt->value.asWhile.pBody, pEnv, szFile );
            break;
         case HB_AST_IF:
         {
            PHB_AST_NODE pElseIf;
            hb_astCheckInferredWrites( pStmt->value.asIf.pThen, pEnv, szFile );
            for( pElseIf = pStmt->value.asIf.pElseIfs; pElseIf; pElseIf = pElseIf->pNext )
               hb_astCheckInferredWrites( pElseIf->value.asElseIf.pBody, pEnv, szFile );
            hb_astCheckInferredWrites( pStmt->value.asIf.pElse, pEnv, szFile );
            break;
         }
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE pCase;
            for( pCase = pStmt->value.asDoCase.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckInferredWrites( pCase->value.asCase.pBody, pEnv, szFile );
            hb_astCheckInferredWrites( pStmt->value.asDoCase.pOtherwise, pEnv, szFile );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE pCase;
            for( pCase = pStmt->value.asSwitch.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckInferredWrites( pCase->value.asCase.pBody, pEnv, szFile );
            hb_astCheckInferredWrites( pStmt->value.asSwitch.pDefault, pEnv, szFile );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_astCheckInferredWrites( pStmt->value.asSeq.pBody, pEnv, szFile );
            hb_astCheckInferredWrites( pStmt->value.asSeq.pRecover, pEnv, szFile );
            hb_astCheckInferredWrites( pStmt->value.asSeq.pAlways, pEnv, szFile );
            break;
         case HB_AST_WITHOBJECT:
            hb_astCheckInferredWrites( pStmt->value.asWithObj.pBody, pEnv, szFile );
            break;
         default:
            break;
      }
   }
}

/* ---- W0038: a FOR EACH variable read after its loop ----
   Harbour restores a FOR EACH loop variable when the loop ends: after
   NEXT it holds what it held before the loop, not the last element. The
   C# loop leaves the last element in the local (the emitter assigns it
   from the foreach temporary), so a read after the loop, before the
   variable is assigned again, sees different values in the two
   languages. In Harbour it is almost never what the author meant ("find
   it, EXIT, use it" reads the value from before the loop). Alex,
   2026-09-29: a scan warning rather than emitting the restore; there is
   no such read in EasiPOS today.

   The walk is textual: the first mention of the variable after NEXT in
   the routine decides. An assignment `v := ...` (its right side read
   first) or another FOR EACH over it passes; any other mention warns. A
   mention inside a codeblock counts as a read. */

/* 0: no mention, 1: read first, 2: assigned first */
static int hb_astFEExprUse( PHB_EXPR pExpr, const char * szVar )
{
   int r;

   if( ! pExpr )
      return 0;
   switch( pExpr->ExprType )
   {
      case HB_ET_VARIABLE:
      case HB_ET_VARREF:
         return pExpr->value.asSymbol.name &&
                hb_stricmp( pExpr->value.asSymbol.name, szVar ) == 0 ? 1 : 0;
      case HB_ET_REFERENCE:
         return hb_astFEExprUse( pExpr->value.asReference, szVar );
      case HB_ET_SEND:
         if( ( r = hb_astFEExprUse( pExpr->value.asMessage.pObject, szVar ) ) != 0 )
            return r;
         return hb_astFEExprUse( pExpr->value.asMessage.pParms, szVar );
      case HB_ET_FUNCALL:
         return hb_astFEExprUse( pExpr->value.asFunCall.pParms, szVar );
      case HB_ET_ARRAYAT:
         if( ( r = hb_astFEExprUse( pExpr->value.asList.pExprList, szVar ) ) != 0 )
            return r;
         return hb_astFEExprUse( pExpr->value.asList.pIndex, szVar );
      case HB_ET_LIST:
      case HB_ET_ARGLIST:
      case HB_ET_MACROARGLIST:
      case HB_ET_ARRAY:
      case HB_ET_HASH:
      case HB_ET_IIF:
      {
         PHB_EXPR pI;
         for( pI = pExpr->value.asList.pExprList; pI; pI = pI->pNext )
            if( ( r = hb_astFEExprUse( pI, szVar ) ) != 0 )
               return r;
         return 0;
      }
      case HB_ET_CODEBLOCK:
      {
         PHB_EXPR pI;
         for( pI = pExpr->value.asCodeblock.pExprList; pI; pI = pI->pNext )
            if( hb_astFEExprUse( pI, szVar ) != 0 )
               return 1;
         return 0;
      }
      default:
         if( pExpr->ExprType == HB_EO_ASSIGN &&
             pExpr->value.asOperator.pLeft &&
             pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE &&
             pExpr->value.asOperator.pLeft->value.asSymbol.name &&
             hb_stricmp( pExpr->value.asOperator.pLeft->value.asSymbol.name,
                         szVar ) == 0 )
            /* the right side is evaluated before the assignment */
            return hb_astFEExprUse( pExpr->value.asOperator.pRight, szVar ) == 1
                   ? 1 : 2;
         if( pExpr->ExprType >= HB_EO_POSTINC )
         {
            if( ( r = hb_astFEExprUse( pExpr->value.asOperator.pLeft, szVar ) ) != 0 )
               return r;
            return hb_astFEExprUse( pExpr->value.asOperator.pRight, szVar );
         }
         return 0;
   }
}

/* Does a FOR EACH's variable list name szVar? */
static HB_BOOL hb_astFENamesVar( PHB_EXPR pVar, const char * szVar )
{
   if( pVar && ( pVar->ExprType == HB_ET_ARGLIST || pVar->ExprType == HB_ET_LIST ) )
   {
      PHB_EXPR pI;
      for( pI = pVar->value.asList.pExprList; pI; pI = pI->pNext )
         if( hb_astFENamesVar( pI, szVar ) )
            return HB_TRUE;
      return HB_FALSE;
   }
   return pVar && ( pVar->ExprType == HB_ET_VARIABLE || pVar->ExprType == HB_ET_VARREF ) &&
          pVar->value.asSymbol.name &&
          hb_stricmp( pVar->value.asSymbol.name, szVar ) == 0;
}

static int hb_astFEStmtsUse( PHB_AST_NODE pStmt, const char * szVar, int * piLine );

static int hb_astFEBlockUse( PHB_AST_NODE pBlock, const char * szVar, int * piLine )
{
   return pBlock && pBlock->type == HB_AST_BLOCK
          ? hb_astFEStmtsUse( pBlock->value.asBlock.pFirst, szVar, piLine ) : 0;
}

/* The first use of szVar in pStmt and the statements after it, in the
   order they are written; *piLine is the line of a read. */
static int hb_astFEStmtsUse( PHB_AST_NODE pStmt, const char * szVar, int * piLine )
{
   for( ; pStmt; pStmt = pStmt->pNext )
   {
      int r = 0;
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            r = hb_astFEExprUse( pStmt->value.asExprStmt.pExpr, szVar );
            break;
         case HB_AST_RETURN:
            r = hb_astFEExprUse( pStmt->value.asReturn.pExpr, szVar );
            break;
         case HB_AST_BREAK:
            r = hb_astFEExprUse( pStmt->value.asBreak.pExpr, szVar );
            break;
         case HB_AST_QOUT:
         case HB_AST_QQOUT:
         {
            PHB_EXPR pI = pStmt->value.asQOut.pExprList;
            if( pI && ( pI->ExprType == HB_ET_LIST || pI->ExprType == HB_ET_ARGLIST ) )
               r = hb_astFEExprUse( pI, szVar );
            else
               for( ; pI && ! r; pI = pI->pNext )
                  r = hb_astFEExprUse( pI, szVar );
            break;
         }
         case HB_AST_LOCAL:
         case HB_AST_STATIC:
         case HB_AST_PUBLIC:
         case HB_AST_PRIVATE:
            r = hb_astFEExprUse( pStmt->value.asVar.pInit, szVar );
            break;
         case HB_AST_IF:
         {
            PHB_AST_NODE pElseIf;
            r = hb_astFEExprUse( pStmt->value.asIf.pCondition, szVar );
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asIf.pThen, szVar, piLine );
            for( pElseIf = pStmt->value.asIf.pElseIfs; pElseIf && ! r;
                 pElseIf = pElseIf->pNext )
            {
               r = hb_astFEExprUse( pElseIf->value.asElseIf.pCondition, szVar );
               if( r == 1 && ! *piLine )
                  *piLine = pElseIf->iLine;
               if( ! r )
                  r = hb_astFEBlockUse( pElseIf->value.asElseIf.pBody, szVar, piLine );
            }
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asIf.pElse, szVar, piLine );
            break;
         }
         case HB_AST_DOWHILE:
            r = hb_astFEExprUse( pStmt->value.asWhile.pCondition, szVar );
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asWhile.pBody, szVar, piLine );
            break;
         case HB_AST_FOR:
            r = hb_astFEExprUse( pStmt->value.asFor.pStart, szVar );
            if( ! r && pStmt->value.asFor.szVar &&
                hb_stricmp( pStmt->value.asFor.szVar, szVar ) == 0 )
               r = 2;
            if( ! r )
               r = hb_astFEExprUse( pStmt->value.asFor.pEnd, szVar );
            if( ! r )
               r = hb_astFEExprUse( pStmt->value.asFor.pStep, szVar );
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asFor.pBody, szVar, piLine );
            break;
         case HB_AST_FOREACH:
            r = hb_astFEExprUse( pStmt->value.asForEach.pEnum, szVar );
            if( ! r && hb_astFENamesVar( pStmt->value.asForEach.pVar, szVar ) )
               r = 2;
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asForEach.pBody, szVar, piLine );
            break;
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE pCase;
            for( pCase = pStmt->value.asDoCase.pCases; pCase && ! r; pCase = pCase->pNext )
            {
               r = hb_astFEExprUse( pCase->value.asCase.pCondition, szVar );
               if( r == 1 && ! *piLine )
                  *piLine = pCase->iLine;
               if( ! r )
                  r = hb_astFEBlockUse( pCase->value.asCase.pBody, szVar, piLine );
            }
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asDoCase.pOtherwise, szVar, piLine );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE pCase;
            r = hb_astFEExprUse( pStmt->value.asSwitch.pSwitch, szVar );
            for( pCase = pStmt->value.asSwitch.pCases; pCase && ! r; pCase = pCase->pNext )
               r = hb_astFEBlockUse( pCase->value.asCase.pBody, szVar, piLine );
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asSwitch.pDefault, szVar, piLine );
            break;
         }
         case HB_AST_BEGINSEQ:
            r = hb_astFEBlockUse( pStmt->value.asSeq.pBody, szVar, piLine );
            if( ! r && pStmt->value.asSeq.szRecoverVar &&
                hb_stricmp( pStmt->value.asSeq.szRecoverVar, szVar ) == 0 )
               r = 2;
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asSeq.pRecover, szVar, piLine );
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asSeq.pAlways, szVar, piLine );
            break;
         case HB_AST_WITHOBJECT:
            r = hb_astFEExprUse( pStmt->value.asWithObj.pObject, szVar );
            if( ! r )
               r = hb_astFEBlockUse( pStmt->value.asWithObj.pBody, szVar, piLine );
            break;
         default:
            break;
      }
      if( r )
      {
         if( r == 1 && ! *piLine )
            *piLine = pStmt->iLine;
         return r;
      }
   }
   return 0;
}

#define HB_FE_MAXDEPTH 64

static void hb_astFEWarnVar( PHB_AST_NODE pStmt, const char * szVar,
                             PHB_AST_NODE * aRest, int nRest,
                             const char * szFile )
{
   int iLine = 0, r, k;

   r = hb_astFEStmtsUse( pStmt->pNext, szVar, &iLine );
   for( k = nRest - 1; ! r && k >= 0; k-- )
      r = hb_astFEStmtsUse( aRest[ k ], szVar, &iLine );
   if( r == 1 )
   {
      char szKey[ 64 ];
      hb_snprintf( szKey, sizeof( szKey ), "W0038:%s", szVar );
      if( ! hb_astHungSeen( iLine, szKey ) )
         fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0038  "
                  "'%s' is read after its FOR EACH (line %d): Harbour has "
                  "restored its value from before the loop, C# keeps the "
                  "last element - keep what the loop found in a variable "
                  "of its own\n",
                  hb_strCollapsePath( szFile ? szFile : "?" ), iLine,
                  szVar, pStmt->iLine );
   }
}

static void hb_astFECheckVars( PHB_AST_NODE pStmt, PHB_EXPR pVar,
                               PHB_AST_NODE * aRest, int nRest,
                               const char * szFile )
{
   if( pVar && ( pVar->ExprType == HB_ET_ARGLIST || pVar->ExprType == HB_ET_LIST ) )
   {
      PHB_EXPR pI;
      for( pI = pVar->value.asList.pExprList; pI; pI = pI->pNext )
         hb_astFECheckVars( pStmt, pI, aRest, nRest, szFile );
   }
   else if( pVar && ( pVar->ExprType == HB_ET_VARIABLE || pVar->ExprType == HB_ET_VARREF ) &&
            pVar->value.asSymbol.name )
      hb_astFEWarnVar( pStmt, pVar->value.asSymbol.name, aRest, nRest, szFile );
}

/* Walk a routine's statements for W0038. aRest holds, for each enclosing
   statement, the statement written after it: where the routine goes on
   once a nested FOR EACH's NEXT is passed and its own block runs out. */
static void hb_astCheckForEachAfter( PHB_AST_NODE pBlock, PHB_AST_NODE * aRest,
                                     int nRest, const char * szFile )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock || pBlock->type != HB_AST_BLOCK || nRest >= HB_FE_MAXDEPTH )
      return;
   for( pStmt = pBlock->value.asBlock.pFirst; pStmt; pStmt = pStmt->pNext )
   {
      aRest[ nRest ] = pStmt->pNext;
      switch( pStmt->type )
      {
         case HB_AST_FOREACH:
            hb_astFECheckVars( pStmt, pStmt->value.asForEach.pVar, aRest, nRest,
                               szFile );
            hb_astCheckForEachAfter( pStmt->value.asForEach.pBody, aRest,
                                     nRest + 1, szFile );
            break;
         case HB_AST_FOR:
            hb_astCheckForEachAfter( pStmt->value.asFor.pBody, aRest, nRest + 1, szFile );
            break;
         case HB_AST_DOWHILE:
            hb_astCheckForEachAfter( pStmt->value.asWhile.pBody, aRest, nRest + 1, szFile );
            break;
         case HB_AST_IF:
         {
            PHB_AST_NODE pElseIf;
            hb_astCheckForEachAfter( pStmt->value.asIf.pThen, aRest, nRest + 1, szFile );
            for( pElseIf = pStmt->value.asIf.pElseIfs; pElseIf; pElseIf = pElseIf->pNext )
               hb_astCheckForEachAfter( pElseIf->value.asElseIf.pBody, aRest,
                                        nRest + 1, szFile );
            hb_astCheckForEachAfter( pStmt->value.asIf.pElse, aRest, nRest + 1, szFile );
            break;
         }
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE pCase;
            for( pCase = pStmt->value.asDoCase.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckForEachAfter( pCase->value.asCase.pBody, aRest,
                                        nRest + 1, szFile );
            hb_astCheckForEachAfter( pStmt->value.asDoCase.pOtherwise, aRest,
                                     nRest + 1, szFile );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE pCase;
            for( pCase = pStmt->value.asSwitch.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckForEachAfter( pCase->value.asCase.pBody, aRest,
                                        nRest + 1, szFile );
            hb_astCheckForEachAfter( pStmt->value.asSwitch.pDefault, aRest,
                                     nRest + 1, szFile );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_astCheckForEachAfter( pStmt->value.asSeq.pBody, aRest, nRest + 1, szFile );
            hb_astCheckForEachAfter( pStmt->value.asSeq.pRecover, aRest, nRest + 1, szFile );
            hb_astCheckForEachAfter( pStmt->value.asSeq.pAlways, aRest, nRest + 1, szFile );
            break;
         case HB_AST_WITHOBJECT:
            hb_astCheckForEachAfter( pStmt->value.asWithObj.pBody, aRest, nRest + 1, szFile );
            break;
         default:
            break;
      }
   }
}

/* ---- W0039: a FOR EACH variable that is an integer by inference only ----
   A FOR EACH over a variable C# declares `long` casts each element to
   long, dropping a fraction Harbour keeps: an integer loop variable acts
   as an integer (Alex, 2026-09-29, plan C9). That is what the source says
   for an `i` name. An `n` name the inference made integer from its other
   uses (a key of an `hn` hash, At()'s result) never said so, and the scan
   cannot see what the loop puts in it, since it does not type a FOR EACH
   variable from the elements. Fixed in source (Alex): an `i` name when
   the elements are whole numbers. */
static void hb_astFEIntegerVar( PHB_AST_NODE pStmt, PHB_EXPR pVar,
                                PHB_AST_NODE pBody, HB_TYPEENV * pEnv,
                                const char * szFile )
{
   const char * szName;
   const char * szType;
   PHB_AST_NODE pDecl;

   if( pVar && ( pVar->ExprType == HB_ET_ARGLIST || pVar->ExprType == HB_ET_LIST ) )
   {
      PHB_EXPR pI;
      for( pI = pVar->value.asList.pExprList; pI; pI = pI->pNext )
         hb_astFEIntegerVar( pStmt, pI, pBody, pEnv, szFile );
      return;
   }
   if( ! pVar || ( pVar->ExprType != HB_ET_VARIABLE && pVar->ExprType != HB_ET_VARREF ) )
      return;
   szName = pVar->value.asSymbol.name;
   if( ! szName || hb_astIsIntegerName( szName ) )
      return;
   szType = hb_typeEnvGet( pEnv, szName );
   if( ! szType || strcmp( szType, "INTEGER" ) != 0 )
      return;
   /* a variable the routine declares: a parameter's type is its slot's */
   for( pDecl = pBody->value.asBlock.pFirst; pDecl; pDecl = pDecl->pNext )
      if( ( pDecl->type == HB_AST_LOCAL || pDecl->type == HB_AST_STATIC ) &&
          pDecl->value.asVar.szName &&
          hb_stricmp( pDecl->value.asVar.szName, szName ) == 0 )
         break;
   if( pDecl )
   {
      char szKey[ 64 ];
      hb_snprintf( szKey, sizeof( szKey ), "W0039:%s", szName );
      if( ! hb_astHungSeen( pStmt->iLine, szKey ) )
         fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0039  "
                  "FOR EACH '%s' is an integer only by inference: C# casts "
                  "each element to long, dropping a fraction Harbour keeps "
                  "- name it i<...> if the elements are whole numbers\n",
                  hb_strCollapsePath( szFile ? szFile : "?" ), pStmt->iLine,
                  szName );
   }
}

static void hb_astCheckForEachInteger( PHB_AST_NODE pBlock, PHB_AST_NODE pBody,
                                       HB_TYPEENV * pEnv, const char * szFile )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock || pBlock->type != HB_AST_BLOCK )
      return;
   for( pStmt = pBlock->value.asBlock.pFirst; pStmt; pStmt = pStmt->pNext )
   {
      switch( pStmt->type )
      {
         case HB_AST_FOREACH:
            hb_astFEIntegerVar( pStmt, pStmt->value.asForEach.pVar, pBody, pEnv,
                                szFile );
            hb_astCheckForEachInteger( pStmt->value.asForEach.pBody, pBody, pEnv, szFile );
            break;
         case HB_AST_FOR:
            hb_astCheckForEachInteger( pStmt->value.asFor.pBody, pBody, pEnv, szFile );
            break;
         case HB_AST_DOWHILE:
            hb_astCheckForEachInteger( pStmt->value.asWhile.pBody, pBody, pEnv, szFile );
            break;
         case HB_AST_IF:
         {
            PHB_AST_NODE pElseIf;
            hb_astCheckForEachInteger( pStmt->value.asIf.pThen, pBody, pEnv, szFile );
            for( pElseIf = pStmt->value.asIf.pElseIfs; pElseIf; pElseIf = pElseIf->pNext )
               hb_astCheckForEachInteger( pElseIf->value.asElseIf.pBody, pBody, pEnv,
                                          szFile );
            hb_astCheckForEachInteger( pStmt->value.asIf.pElse, pBody, pEnv, szFile );
            break;
         }
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE pCase;
            for( pCase = pStmt->value.asDoCase.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckForEachInteger( pCase->value.asCase.pBody, pBody, pEnv, szFile );
            hb_astCheckForEachInteger( pStmt->value.asDoCase.pOtherwise, pBody, pEnv,
                                       szFile );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE pCase;
            for( pCase = pStmt->value.asSwitch.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckForEachInteger( pCase->value.asCase.pBody, pBody, pEnv, szFile );
            hb_astCheckForEachInteger( pStmt->value.asSwitch.pDefault, pBody, pEnv,
                                       szFile );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_astCheckForEachInteger( pStmt->value.asSeq.pBody, pBody, pEnv, szFile );
            hb_astCheckForEachInteger( pStmt->value.asSeq.pRecover, pBody, pEnv, szFile );
            hb_astCheckForEachInteger( pStmt->value.asSeq.pAlways, pBody, pEnv, szFile );
            break;
         case HB_AST_WITHOBJECT:
            hb_astCheckForEachInteger( pStmt->value.asWithObj.pBody, pBody, pEnv, szFile );
            break;
         default:
            break;
      }
   }
}

/* W0041 for each RETURN of a function declared szDecl */
static void hb_astCheckDeclReturns( PHB_AST_NODE pBlock, HB_TYPEENV * pEnv,
                                    const char * szDecl, const char * szFile,
                                    const char * szFunc )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock || pBlock->type != HB_AST_BLOCK )
      return;
   for( pStmt = pBlock->value.asBlock.pFirst; pStmt; pStmt = pStmt->pNext )
   {
      PHB_AST_NODE pCase;
      switch( pStmt->type )
      {
         case HB_AST_RETURN:
            if( pStmt->value.asReturn.pExpr )
            {
               char szWhat[ 160 ];
               hb_snprintf( szWhat, sizeof( szWhat ), "returning %%s from '%s'",
                            szFunc ? szFunc : "?" );
               hb_astDeclCheckExpr( szDecl, pStmt->value.asReturn.pExpr, pEnv,
                                    szFile, pStmt->iLine, szFunc, szWhat );
               /* NARROW-RET: a decimal returned from a function declared
                  AS INTEGER, which the RETURN casts to long */
               if( hb_stricmp( szDecl, "INTEGER" ) == 0 )
               {
                  const char * szRet = hb_astInferExprType( pStmt->value.asReturn.pExpr, pEnv );
                  if( szRet && hb_stricmp( szRet, "NUMERIC" ) == 0 &&
                      ! hb_astIsWholeByValue( pStmt->value.asReturn.pExpr, pEnv ) )
                     hb_auditEmit( "NARROW-RET", szFile, pStmt->iLine, szFunc ? szFunc : "?",
                                   "a decimal returned from a function declared AS INTEGER, cast (long)",
                                   "make the value whole (an i name, Int()), or declare AS NUMERIC" );
               }
            }
            break;
         case HB_AST_IF:
            hb_astCheckDeclReturns( pStmt->value.asIf.pThen, pEnv, szDecl, szFile, szFunc );
            for( pCase = pStmt->value.asIf.pElseIfs; pCase; pCase = pCase->pNext )
               hb_astCheckDeclReturns( pCase->value.asElseIf.pBody, pEnv, szDecl, szFile, szFunc );
            hb_astCheckDeclReturns( pStmt->value.asIf.pElse, pEnv, szDecl, szFile, szFunc );
            break;
         case HB_AST_DOWHILE:
            hb_astCheckDeclReturns( pStmt->value.asWhile.pBody, pEnv, szDecl, szFile, szFunc );
            break;
         case HB_AST_FOR:
            hb_astCheckDeclReturns( pStmt->value.asFor.pBody, pEnv, szDecl, szFile, szFunc );
            break;
         case HB_AST_FOREACH:
            hb_astCheckDeclReturns( pStmt->value.asForEach.pBody, pEnv, szDecl, szFile, szFunc );
            break;
         case HB_AST_DOCASE:
            for( pCase = pStmt->value.asDoCase.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckDeclReturns( pCase->value.asCase.pBody, pEnv, szDecl, szFile, szFunc );
            hb_astCheckDeclReturns( pStmt->value.asDoCase.pOtherwise, pEnv, szDecl, szFile, szFunc );
            break;
         case HB_AST_SWITCH:
            for( pCase = pStmt->value.asSwitch.pCases; pCase; pCase = pCase->pNext )
               hb_astCheckDeclReturns( pCase->value.asCase.pBody, pEnv, szDecl, szFile, szFunc );
            hb_astCheckDeclReturns( pStmt->value.asSwitch.pDefault, pEnv, szDecl, szFile, szFunc );
            break;
         case HB_AST_BEGINSEQ:
            hb_astCheckDeclReturns( pStmt->value.asSeq.pBody, pEnv, szDecl, szFile, szFunc );
            hb_astCheckDeclReturns( pStmt->value.asSeq.pRecover, pEnv, szDecl, szFile, szFunc );
            hb_astCheckDeclReturns( pStmt->value.asSeq.pAlways, pEnv, szDecl, szFile, szFunc );
            break;
         case HB_AST_WITHOBJECT:
            hb_astCheckDeclReturns( pStmt->value.asWithObj.pBody, pEnv, szDecl, szFile, szFunc );
            break;
         default:
            break;
      }
   }
}

/* W0040: a declaration naming a class nothing defines — decided by the
   scan's last pass, when the reftab holds every class (scan.py's
   LAST_PASS_CODES) */
void hb_astDeclCheckKnown( void * pRefTab, const char * szDecl,
                           const char * szName, const char * szFile, int iLine )
{
   if( pRefTab && szDecl && ! hb_astDeclKnown( pRefTab, szDecl ) )
   {
      char szMsg[ 256 ];
      const char * szIn = szDecl;
      /* a type parameter at any depth: ARRAY OF ARRAY OF T, HASH OF … */
      while( szIn && ! hb_astTypeParamOf( szIn ) )
         szIn = hb_astArrayElemType( szIn ) ? hb_astArrayElemType( szIn ) :
                hb_astHashValueType( szIn );
      if( szIn )
         hb_snprintf( szMsg, sizeof( szMsg ),
                      "'%s' is declared %s: a type parameter is only a "
                      "function's own ARRAY OF T, on its parameters, return and locals",
                      szName ? szName : "?", szDecl );
      else
         hb_snprintf( szMsg, sizeof( szMsg ),
                      "'%s' is declared %s, a class nothing defines",
                      szName ? szName : "?", szDecl );
      hb_astDeclWarn( "W0040", szFile, iLine, szName, szMsg );
   }
}

/* A declared variable (`AS CLASS X`, `AS ARRAY OF …`): its type, in its
   class's spelling, is fixed in the env */
static void hb_astDeclareVar( HB_TYPEENV * pEnv, const char * szName,
                              const char * szDecl, void * pRefTab,
                              const char * szFile, int iLine )
{
   int cName, cDecl;
   if( ! szName || ! szDecl )
      return;
   hb_typeEnvDeclare( pEnv, szName, hb_astDeclCanon( pRefTab, szDecl ) );
   hb_astDeclCheckKnown( pRefTab, szDecl, szName, szFile, iLine );
   /* W0035: a typed hash's declared key kind against the name's (`hnX AS
      STRING HASH`): the name declares the keys too, and the subscripts are
      checked against it */
   cName = hb_astHashNameKeys( szName );
   cDecl = hb_astHashKeyKind( szDecl );
   if( cName && cDecl && cName != cDecl )
   {
      char szMsg[ 256 ];
      hb_snprintf( szMsg, sizeof( szMsg ),
                   "'%s' is declared %s, a hash keyed by %s, but its name declares "
                   "one keyed by %s", szName, szDecl,
                   cDecl == 'N' ? "numbers" : "strings",
                   cName == 'N' ? "numbers" : "strings" );
      hb_astDeclWarn( "W0035", szFile, iLine, szName, szMsg );
   }
   /* W0035 for an array: the elements an array name declares (`acNames`)
      against the declaration's; a FIXED array of the same is one */
   {
      const char * szNamed = hb_astArrayNameType( szName );
      const char * szElem = hb_astArrayElemType( hb_astDeclCanon( pRefTab, szDecl ) );
      if( szNamed && ! ( szElem &&
                         hb_stricmp( szElem, hb_astArrayElemType( szNamed ) ) == 0 ) )
      {
         char szMsg[ 256 ];
         hb_snprintf( szMsg, sizeof( szMsg ),
                      "'%s' is declared %s, but its name declares %s",
                      szName, szDecl, szNamed );
         hb_astDeclWarn( "W0035", szFile, iLine, szName, szMsg );
      }
   }
}

const char * hb_astPropagate( PHB_AST_NODE pFunc, PHB_AST_NODE pClassList,
                              void * pRefTab, const char * szFuncKey,
                              const char * szFile )
{
   PHB_AST_NODE pBody = pFunc ? pFunc->value.asFunc.pBody : NULL;
   const char * szDeclRet = NULL;
   HB_TYPEENV env;
   PHB_AST_NODE pStmt;
   HB_BOOL fChanged;
   const char * szRetType = NULL;
   HB_BOOL fConflict = HB_FALSE;
   HB_BOOL fSawUnknown = HB_FALSE;
   PHB_REFTAB pSavedPropRefTab;
   char szSavedTypeParams[ HB_AST_TYPEPARAMS + 1 ];

   if( ! pBody || pBody->type != HB_AST_BLOCK )
      return NULL;

   /* Publish the reftab to hb_astInferFromPrefix's class-from-name
      check for the duration of this pass. Save/restore rather than
      clear-to-NULL so codegen callers (which publish the reftab for
      the whole emit pass via hb_astSetPrefixReftab) keep it in scope
      once nested propagate calls return. */
   pSavedPropRefTab = s_pPropRefTab;
   s_pPropRefTab = ( PHB_REFTAB ) pRefTab;
   /* the type parameters this function declares, for hb_astDeclKnown */
   memcpy( szSavedTypeParams, s_szTypeParams, sizeof( s_szTypeParams ) );
   hb_astFuncTypeParams( pFunc, pRefTab && szFuncKey ?
                         hb_refTabParamCount( ( PHB_REFTAB ) pRefTab, szFuncKey ) : -1,
                         s_szTypeParams );
   if( pClassList )
      hb_astSetFileDecls( pClassList );   /* its #defines: constant subscripts */

   s_iIntCand = 0;   /* per-function int-candidate audit tracking */
   s_iBlankVar = 0;  /* and what its locals are given (EXACT-BLANKS) */

   hb_typeEnvInit( &env, ( PHB_REFTAB ) pRefTab, szFile );
   if( szFuncKey )
      hb_strncpy( env.szFuncKey, szFuncKey, sizeof( env.szFuncKey ) - 1 );

   /* Method bodies carry their class in the reftab func key
      (`Class::Class__Method`) — keep it in the env so member-level
      evidence (MEMBER-TYPE audit) can attribute Self sends. STATIC
      free functions use `FileBase::Name` keys with the same separator;
      only a tail that repeats the prefix + "__" is a method key. */
   if( szFuncKey )
   {
      const char * szSep = strstr( szFuncKey, "::" );
      HB_SIZE nCls = szSep ? ( HB_SIZE ) ( szSep - szFuncKey ) : 0;
      if( nCls > 0 && nCls < sizeof( env.szSelfClass ) &&
          hb_strnicmp( szSep + 2, szFuncKey, nCls ) == 0 &&
          szSep[ 2 + nCls ] == '_' && szSep[ 3 + nCls ] == '_' )
      {
         memcpy( env.szSelfClass, szFuncKey, nCls );
         env.szSelfClass[ nCls ] = '\0';
      }
   }

   /* Seed parameter types from the reftab. When a previous scan pass
      refined a callee parameter from OBJECT to a specific class (e.g.
      ecr.prg pushes Transaction for ECRTran:oTransaction), this
      function's env needs to see that refined type so downstream call
      sites propagate it further. Without this, each intermediate
      function re-seeds from Hungarian → OBJECT, breaking the chain. */
   if( szFuncKey && pRefTab )
   {
      int nParams = hb_refTabParamCount( ( PHB_REFTAB ) pRefTab, szFuncKey );
      int i;
      for( i = 0; i < nParams; i++ )
      {
         const HB_REFPARAM * p = hb_refTabParam( ( PHB_REFTAB ) pRefTab,
                                                   szFuncKey, i );
         if( p && p->szName && p->szType &&
             hb_stricmp( p->szType, "USUAL" ) != 0 )
         {
            /* OBJECT is only the `o` prefix's default on a slot no caller
               refined; the name says more where it names a class, as it
               does for any other variable (hb_astInferFromPrefix), so
               `oTransaction` in a method nothing calls statically
               (Paypoint:Event()) still reads as Transaction. */
            const char * szSeed = p->szType;
            if( hb_stricmp( szSeed, "OBJECT" ) == 0 )
            {
               const char * szName = hb_astInferFromPrefix( p->szName );
               if( szName && hb_astIsClassType( szName ) )
                  szSeed = szName;
            }
            if( strncmp( szSeed, "BLOCK<", 6 ) == 0 )
            {
               HB_TYPEENV_ENTRY * pEntry;
               hb_typeEnvSet( &env, p->szName, "BLOCK" );
               pEntry = hb_typeEnvEntry( &env, p->szName );
               if( pEntry )
                  pEntry->szBlockSig = hb_astIntern( szSeed, strlen( szSeed ) );
            }
            else
               hb_typeEnvSet( &env, p->szName, szSeed );
         }
      }
   }

   /* The file's declared statics (`STATIC saShelf AS ARRAY OF CLASS X` at
      file level, in the body of the file's first function), so a body
      reading or writing one knows its type — unless a local or parameter
      of the same name hides it. */
   if( s_pFileFuncs && s_pFileFuncs != pFunc &&
       s_pFileFuncs->type == HB_AST_FUNCTION &&
       s_pFileFuncs->value.asFunc.pBody &&
       s_pFileFuncs->value.asFunc.pBody->type == HB_AST_BLOCK &&
       pFunc && pFunc->type == HB_AST_FUNCTION )
   {
      PHB_AST_NODE pDecl;
      for( pDecl = s_pFileFuncs->value.asFunc.pBody->value.asBlock.pFirst;
           pDecl; pDecl = pDecl->pNext )
      {
         PHB_HVAR pVar;
         if( pDecl->type != HB_AST_STATIC || ! pDecl->value.asVar.szDeclType )
            continue;
         for( pVar = pFunc->value.asFunc.pParams; pVar; pVar = pVar->pNext )
            if( pVar->szName && hb_stricmp( pVar->szName, pDecl->value.asVar.szName ) == 0 )
               break;
         if( ! pVar )
            hb_typeEnvDeclare( &env, pDecl->value.asVar.szName,
                               hb_astDeclCanon( pRefTab, pDecl->value.asVar.szDeclType ) );
      }
   }

   /* Declared parameters and locals (`p AS CLASS X`, `a AS ARRAY OF …`;
      the function's variable records list both): what the declaration
      says, and nothing in the body moves it. */
   if( pFunc && pFunc->type == HB_AST_FUNCTION )
   {
      PHB_HVAR pVar;
      for( pVar = pFunc->value.asFunc.pParams; pVar; pVar = pVar->pNext )
         if( pVar->szDeclType )
            hb_astDeclareVar( &env, pVar->szName, pVar->szDeclType, pRefTab,
                              szFile, pVar->iDeclLine );
      if( pFunc->value.asFunc.szDeclType )
      {
         szDeclRet = hb_astDeclCanon( pRefTab, pFunc->value.asFunc.szDeclType );
         if( pRefTab && ! hb_astDeclKnown( pRefTab, pFunc->value.asFunc.szDeclType ) )
         {
            char szMsg[ 256 ];
            hb_snprintf( szMsg, sizeof( szMsg ),
                         "'%s' is declared to return %s, a class nothing defines",
                         pFunc->value.asFunc.szName ? pFunc->value.asFunc.szName : "?",
                         pFunc->value.asFunc.szDeclType );
            hb_astDeclWarn( "W0040", szFile, pFunc->iLine,
                            pFunc->value.asFunc.szName, szMsg );
         }
      }
   }

   /* Pass 0: Seed class DATA member types from all class definitions.
      This allows SELF:member expressions to resolve to specific types. */
   {
      PHB_AST_NODE pClass = pClassList;
      while( pClass )
      {
         if( pClass->type == HB_AST_CLASS )
         {
            PHB_AST_NODE pMember = pClass->value.asClass.pMembers;
            while( pMember )
            {
               if( pMember->type == HB_AST_CLASSDATA )
               {
                  const char * szType;
                  if( pMember->value.asClassData.szType )
                     /* a declared class in its definition's spelling */
                     szType = hb_astDeclCanon( pRefTab,
                                 pMember->value.asClassData.szType );
                  else
                     szType = hb_astInferTypeFromInit(
                        pMember->value.asClassData.szName,
                        pMember->value.asClassData.szInit );
                  if( szType )
                     hb_typeEnvSet( &env, pMember->value.asClassData.szName, szType );
               }
               pMember = pMember->pNext;
            }
         }
         pClass = pClass->pNext;
      }
   }

   /* Pass 1: Seed from declarations.
      First try the env-aware inferencer on the initializer expression
      (so e.g. constructor patterns `LOCAL oCalc := Foo():New()` give
      the actual class name). Fall back to the simpler Hungarian-only
      inferencer for cases the env-aware one can't decide. */
   pStmt = pBody->value.asBlock.pFirst;
   while( pStmt )
   {
      if( ( pStmt->type == HB_AST_LOCAL || pStmt->type == HB_AST_STATIC ) &&
          pStmt->value.asVar.szDeclType )
      {
         /* declared (a static is not among the function's locals, so it
            is declared here; a local again, harmlessly); the initializer
            is checked against the declaration (W0041), but `LOCAL a[ n ]`,
            whose pInit is its dimensions */
         hb_astDeclareVar( &env, pStmt->value.asVar.szName,
                           pStmt->value.asVar.szDeclType, pRefTab, szFile,
                           pStmt->iLine );
         if( pStmt->value.asVar.pInit && ! pStmt->value.asVar.fArrayDim )
            hb_astCheckOneAssign( pStmt->value.asVar.szName,
                                  pStmt->value.asVar.pInit, &env, szFile,
                                  pStmt->iLine );
      }
      else if( pStmt->type == HB_AST_LOCAL || pStmt->type == HB_AST_STATIC || pStmt->type == HB_AST_PUBLIC || pStmt->type == HB_AST_PRIVATE )
      {
         const char * szType = NULL;
         /* W0024: an initializer whose type contradicts the variable's
            Hungarian prefix — `local aFoo := { => }` (init is a HASH but
            `a` says ARRAY). Same dedup as the assignment-statement check
            below, so the warning fires once per (line, name). */
         if( pStmt->value.asVar.pInit )
            hb_astCheckOneAssign( pStmt->value.asVar.szName,
                                  pStmt->value.asVar.pInit, &env, szFile,
                                  pStmt->iLine );
         if( pStmt->value.asVar.pInit )
            szType = hb_astNameOverInit( pStmt->value.asVar.szName,
               hb_astInferExprType( pStmt->value.asVar.pInit, &env ) );
         if( ! szType )
            szType = hb_astInferType( pStmt->value.asVar.szName,
                                      pStmt->value.asVar.pInit );
         hb_typeEnvSet( &env, pStmt->value.asVar.szName, szType );
         if( pStmt->value.asVar.pInit )
            hb_astBlockSigAssign( pStmt->value.asVar.szName, pStmt->value.asVar.pInit, &env );
      }
      pStmt = pStmt->pNext;
   }

   /* Pass 1.5: emit W0024 where an assignment's RHS contradicts the
      lvalue's Hungarian prefix. Runs once on the Pass-1-seeded env so it
      sees the strict initial typing, not the lenient post-propagation
      one. Non-halting; codegen continues. */
   hb_astCheckHungarianMismatch( pBody, &env, szFile );
   {
      /* W0038: a FOR EACH variable read after its loop */
      PHB_AST_NODE aRest[ HB_FE_MAXDEPTH ];
      hb_astCheckForEachAfter( pBody, aRest, 0, szFile );
   }

   /* Pass 2: Walk assignments and propagate (iterate until stable).
      The hash-key observation walker runs in the same fixed point so
      a subscript-derived HASHN/HASHC upgrade feeds later assignment
      inference and vice versa. */
   do
   {
      fChanged = HB_FALSE;
      hb_astPropagateBlock( pBody, &env, &fChanged );
      hb_astObserveBlock( pBody, &env, &fChanged );
   }
   while( fChanged );

   /* Pass 2.5: apply int candidacy. A LOCAL/STATIC whose numeric life
      is purely index-shaped upgrades NUMERIC → INTEGER (C# int; int
      widens to decimal implicitly so every consumer boundary is
      free). Restricted to variables DECLARED in this body — a
      parameter's C# type comes from its reftab slot, which merges
      toward decimal across callers, and retyping only the env side
      would split the signature from the body. Hard-disqualified
      index users (division / fractional value) get W0026 at the
      disqualifying site instead of a silent demotion. A local that
      earns INTEGER may be all that kept another from it (`j := i + 1`
      read while `i` was still a NUMERIC), so the soft marks are taken
      again with what was earned, until nothing more is. */
   {
      int i;
      HB_BOOL fEarned;
      do
      {
         fEarned = HB_FALSE;
         for( i = 0; i < s_iIntCand; i++ )
         {
            /* The other direction: a local its initializer typed INTEGER —
               `LOCAL nMask := hb_bitAnd(...)`, `:= oTrans:nSaleIndex`, `:=
               GetFlagI(...)` — that later takes a fraction (a division, a
               literal with decimals) goes back to decimal: every write into
               a long is cast, and the cast would drop what Harbour keeps
               (test121). An `i` name stays long; W0024 named the site. */
            if( s_aIntCand[ i ].fNonIntHard &&
                ! hb_astIsIntegerName( s_aIntCand[ i ].szName ) )
            {
               const char * szCur = hb_typeEnvGet( &env, s_aIntCand[ i ].szName );
               PHB_AST_NODE pDecl = pBody->value.asBlock.pFirst;
               for( ; szCur && strcmp( szCur, "INTEGER" ) == 0 && pDecl;
                    pDecl = pDecl->pNext )
                  if( ( pDecl->type == HB_AST_LOCAL ||
                        pDecl->type == HB_AST_STATIC ) &&
                      pDecl->value.asVar.szName &&
                      hb_stricmp( pDecl->value.asVar.szName,
                                  s_aIntCand[ i ].szName ) == 0 )
                  {
                     hb_typeEnvSet( &env, s_aIntCand[ i ].szName, "NUMERIC" );
                     break;
                  }
            }
            /* Two positive signals earn INTEGER: index-shaped use (a
               subscript MUST be int) and sink flow (the value is written
               into an INTEGER member/field). Either, absent a
               disqualifier, upgrades the local. */
            if( ! s_aIntCand[ i ].fIndexUsed && ! s_aIntCand[ i ].fSinkUsed )
               continue;
            if( s_aIntCand[ i ].fNonIntHard )
               continue;
            if( ! s_aIntCand[ i ].fNonIntSoft )
            {
               PHB_AST_NODE pDecl = pBody->value.asBlock.pFirst;
               while( pDecl )
               {
                  if( ( pDecl->type == HB_AST_LOCAL ||
                        pDecl->type == HB_AST_STATIC ) &&
                      pDecl->value.asVar.szName &&
                      hb_stricmp( pDecl->value.asVar.szName,
                                  s_aIntCand[ i ].szName ) == 0 )
                  {
                     const char * szCur = hb_typeEnvGet(
                        &env, s_aIntCand[ i ].szName );
                     if( szCur && strcmp( szCur, "NUMERIC" ) == 0 )
                     {
                        hb_typeEnvSet( &env, s_aIntCand[ i ].szName,
                                       "INTEGER" );
                        fEarned = HB_TRUE;
                     }
                     break;
                  }
                  pDecl = pDecl->pNext;
               }
            }
         }
         if( fEarned )
         {
            for( i = 0; i < s_iIntCand; i++ )
               s_aIntCand[ i ].fNonIntSoft = HB_FALSE;
            hb_astObserveBlock( pBody, &env, &fChanged );
         }
      }
      while( fEarned );

      for( i = 0; i < s_iIntCand; i++ )
      {
         if( ! s_aIntCand[ i ].fIndexUsed && ! s_aIntCand[ i ].fSinkUsed )
            continue;
         if( s_aIntCand[ i ].fNonIntHard )
         {
            /* Only the index signal warrants W0026: "you index with it
               but it can't be int." A sink-only conflict (a fractional
               value written into an int member) is already flagged as
               W0029 at the write site — don't double-warn; just leave
               it decimal. An `i` name is long whatever happens; W0024 has
               already named its fraction at the site. */
            if( s_aIntCand[ i ].fIndexUsed &&
                ! hb_astIsIntegerName( s_aIntCand[ i ].szName ) &&
                ! hb_astHungSeen( s_aIntCand[ i ].iNonIntLine,
                                  s_aIntCand[ i ].szName ) )
               fprintf( stderr,
                  "hbtranspiler: %s(%d): warning W0026  "
                  "'%s' is used as an array/hash index but a division "
                  "or fractional value here forces it to stay decimal "
                  "— wrap the expression with int() or keep decimal\n",
                  hb_strCollapsePath( szFile ? szFile : "?" ),
                  s_aIntCand[ i ].iNonIntLine,
                  s_aIntCand[ i ].szName );
         }
      }
   }

   /* W0039: a FOR EACH variable Pass 2.5 made an integer, which its
      name does not say */
   hb_astCheckForEachInteger( pBody, pBody, &env, szFile );

   /* Pass 3: Update LOCAL/STATIC AST nodes whose propagated type is
      more specific than what Hungarian/initializer inference produced.
      "More specific" covers two cases:
        - declared as USUAL (any specific type wins)
        - declared as OBJECT but the env now has a concrete class name
          (e.g. `LOCAL oCalc := Foo():New()` — Hungarian gives OBJECT,
          but Pass 1's env-aware seeding records `Foo`) */
   pStmt = pBody->value.asBlock.pFirst;
   while( pStmt )
   {
      if( ( pStmt->type == HB_AST_LOCAL || pStmt->type == HB_AST_STATIC ) &&
          pStmt->value.asVar.szDeclType )
         /* declared: the emitter declares it as the declaration says */
         pStmt->value.asVar.szAlias = hb_typeEnvGet( &env, pStmt->value.asVar.szName );
      else if( pStmt->type == HB_AST_LOCAL || pStmt->type == HB_AST_STATIC || pStmt->type == HB_AST_PUBLIC || pStmt->type == HB_AST_PRIVATE )
      {
         const char * szCurType = hb_astInferType( pStmt->value.asVar.szName,
                                                   pStmt->value.asVar.pInit );
         const char * szPropType = hb_typeEnvGet( &env, pStmt->value.asVar.szName );
         HB_BOOL fOverride = HB_FALSE;

         if( strcmp( szCurType, "USUAL" ) == 0 &&
             szPropType && strcmp( szPropType, "USUAL" ) != 0 )
            fOverride = HB_TRUE;
         /* The other way: a name that commits to no type (x, or no
            prefix) typed by its initializer, then proved to hold
            anything — frozen USUAL by RECOVER USING (Pass 2) — is USUAL,
            not the initializer's type. */
         else if( szPropType && strcmp( szPropType, "USUAL" ) == 0 &&
                  strcmp( szCurType, "USUAL" ) != 0 &&
                  hb_typeEnvFrozenUsual( &env, pStmt->value.asVar.szName ) &&
                  ( ! hb_astInferFromPrefix( pStmt->value.asVar.szName ) ||
                    strcmp( hb_astInferFromPrefix( pStmt->value.asVar.szName ),
                            "USUAL" ) == 0 ) )
            fOverride = HB_TRUE;
         else if( strcmp( szCurType, "OBJECT" ) == 0 &&
                  szPropType && strcmp( szPropType, "OBJECT" ) != 0 &&
                  strcmp( szPropType, "USUAL" ) != 0 )
            fOverride = HB_TRUE;
         /* A record, FIXED array or typed list and another value: dynamic,
            whatever the prefix (hb_typeEnvFreezeMixed) */
         else if( hb_typeEnvMixed( &env, pStmt->value.asVar.szName ) )
            fOverride = HB_TRUE;
         /* Name-seeded class (weak hint from `o<ClassName>`): the env
            may hold a different class proved by an assignment — that
            evidence wins over the name-derived guess. */
         else if( hb_astIsNameSeededClass( pStmt->value.asVar.szName,
                                           szCurType ) &&
                  szPropType && strcmp( szPropType, szCurType ) != 0 &&
                  strcmp( szPropType, "USUAL" ) != 0 &&
                  strcmp( szPropType, "OBJECT" ) != 0 )
            fOverride = HB_TRUE;
         /* Weak HASH upgraded to a key-typed HASHC/HASHN by the RHS
            or the subscript observations in Pass 2. */
         else if( strcmp( szCurType, "HASH" ) == 0 &&
                  szPropType && strcmp( szPropType, "HASH" ) != 0 &&
                  hb_astIsHashFamily( szPropType ) )
            fOverride = HB_TRUE;
         /* An `a` name holding a record, a FIXED array or a typed list
            (plan C12): the class, the C# array or the List<string> the
            value is, from an assignment. */
         else if( strcmp( szCurType, "ARRAY" ) == 0 && szPropType &&
                  ( hb_astIsTypedStorage( szPropType ) ||
                    hb_astIsRecordType( pRefTab, szPropType ) ) )
            fOverride = HB_TRUE;
         /* NUMERIC upgraded to INTEGER by Pass 2.5 index candidacy. */
         else if( strcmp( szCurType, "NUMERIC" ) == 0 &&
                  szPropType && strcmp( szPropType, "INTEGER" ) == 0 )
            fOverride = HB_TRUE;
         /* ...and the other way: an INTEGER initializer (a call returning
            long, an integral #define) Pass 2.5 sent back to decimal
            because the local later takes a fraction. Only that demotion
            leaves the env NUMERIC under an INTEGER initializer. */
         else if( strcmp( szCurType, "INTEGER" ) == 0 &&
                  szPropType && strcmp( szPropType, "NUMERIC" ) == 0 )
            fOverride = HB_TRUE;
         /* Audit: a hash whose keys never resolved — defaults to
            string-keyed emission on faith. */
         else if( strcmp( szCurType, "HASH" ) == 0 &&
                  ( ! szPropType ||
                    strcmp( szPropType, "HASH" ) == 0 ) )
            hb_auditEmit( "HASH-WEAK", szFile, pStmt->iLine,
               pStmt->value.asVar.szName,
               "hash keys never inferred — emitting string-keyed",
               "fine if string-keyed; else add a key-typed literal "
               "or subscript" );

         if( fOverride )
            pStmt->value.asVar.szAlias = szPropType;
      }
      pStmt = pStmt->pNext;
   }

   /* W0041 for writes into what inference made a record, a FIXED array or
      a typed list (Pass 1.5 saw only the declarations) */
   hb_astCheckInferredWrites( pBody, &env, szFile );

   /* Pass 4: Infer return type from RETURN statements */
   hb_astCollectReturnTypes( pBody, &env, &szRetType, &fConflict, &fSawUnknown );

   /* A declared return type (`FUNCTION f() AS CLASS X`, the class body's
      `METHOD M() AS …`) is the function's type whatever the RETURNs say;
      each RETURN is checked against it (W0041). */
   if( szDeclRet )
      hb_astCheckDeclReturns( pBody, &env, szDeclRet, szFile,
                              pFunc->value.asFunc.szName );

   /* Pass 5: Refine callee parameter types from call sites in this
      body. Only runs when the refTab is available (the scanner in
      -GF mode always supplies it; legacy callers that don't have a
      table get this skipped and behave as before). */
   env.szDeclRet = szDeclRet;
   if( env.pRefTab )
   {
      s_iWiden = 0;
      s_iList = 0;
      s_pRefineFunc = pFunc;
      hb_astRefineBlock( pBody, &env );
      s_pRefineFunc = NULL;
      hb_astWidenEmit( pFunc, pBody, &env );
      hb_astListEmit( pBody, &env );
   }

   {
      const char * szResult;
      if( szDeclRet )
         szResult = szDeclRet;
      else if( fConflict )
         szResult = "USUAL";
      /* Mixed: at least one RETURN was uninferrable. The function is
         effectively polymorphic at the call site — don't pin it to the
         one branch we could type, or W0024 mis-fires at correctly-typed
         callers of the other branch (e.g. ADTRange returning either a
         string sentinel or an aADTRange array). Leaves "only
         uninferrable returns" as NULL — no info, reftab retains its
         prior default. */
      else if( fSawUnknown && szRetType )
         szResult = "USUAL";
      else
         szResult = szRetType;

      if( hb_auditActive() )
      {
         const char * szFn = szFuncKey ? szFuncKey : "?";
         int iBodyLine = pBody->iLine;
         int i;
         if( szDeclRet )
            ;   /* a declared return type: the RETURNs do not decide it */
         else if( fConflict )
            hb_auditEmit( "RET-SENTINEL", szFile, iBodyLine, szFn,
               "RETURN types conflict — function degrades to USUAL",
               "return NIL for no-result, or split the function" );
         else if( fSawUnknown && szRetType )
            hb_auditEmit( "RET-SENTINEL", szFile, iBodyLine, szFn,
               "typed and uninferrable RETURNs mix — degrades to USUAL",
               "type the uninferrable branch or return NIL" );
         for( i = 0; i < s_iIntCand; i++ )
         {
            char szSym[ 160 ];
            if( ! s_aIntCand[ i ].fIndexUsed )
               continue;
            hb_snprintf( szSym, sizeof( szSym ), "%s:%s",
                         szFn, s_aIntCand[ i ].szName );
            if( s_aIntCand[ i ].fNonIntHard )
               hb_auditEmit( "INT-CONFLICT", szFile,
                  s_aIntCand[ i ].iNonIntLine, szSym,
                  "index-used but division / fractional value keeps "
                  "it decimal (W0026 fired)",
                  "wrap the expression with int() or keep decimal" );
            else if( s_aIntCand[ i ].fNonIntSoft )
            {
               /* a name whose prefix says whole number is one whatever
                  is assigned to it: nothing is left to earn */
               const char * szByName = hb_astInferFromPrefix( s_aIntCand[ i ].szName );
               const char * szNow = hb_typeEnvGet( &env, s_aIntCand[ i ].szName );
               if( szByName && strcmp( szByName, "INTEGER" ) == 0 )
                  continue;
               /* nor one its initializer made whole, which a pass by
                  reference to a whole-number parameter leaves so */
               if( szNow && strcmp( szNow, "INTEGER" ) == 0 )
                  continue;
               hb_auditEmit( "INT-CONFLICT", szFile,
                  s_aIntCand[ i ].iNonIntLine, szSym,
                  "index-used but a non-integral assignment or @pass "
                  "keeps it decimal (soft, no warning)",
                  "make the assignment provably integral (int(), "
                  "Len(), literals) to earn C# int" );
            }
            /* Clean candidates now EMIT as C# int — working as
               intended, so no audit row: the report is for
               insufficiencies, and hundreds of success stories would
               bury the actionable debt. (INT-CANDIDATE was the
               pre-implementation measurement category.) */
         }
      }

      /* Pair with the entry save so an outer codegen-set reftab (or a
         nesting propagate call) is restored. */
      s_pPropRefTab = pSavedPropRefTab;
      memcpy( s_szTypeParams, szSavedTypeParams, sizeof( s_szTypeParams ) );
      return szResult;
   }
}
