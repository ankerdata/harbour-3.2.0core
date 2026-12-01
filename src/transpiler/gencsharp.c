/*
 * Harbour Transpiler - C# code emitter
 *
 * Copyright 2026 harbour.github.io
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2, or (at your option)
 * any later version.
 */

#include "hbcomp.h"
#include "hbast.h"
#include "hbdate.h"
#include "hbreftab.h"
#include "hbfunctab.h"
#include "hbdefinemap.h"
#include "hbfieldtypes.h"
#include "hbhbxcanon.h"
#include "hbfilecase.h"

/* Forward declarations */
static void hb_csEmitExpr( PHB_EXPR pExpr, FILE * yyc, HB_BOOL fParen );
static void hb_csEmitNode( PHB_AST_NODE pNode, FILE * yyc, int iIndent );
static void hb_csEmitBlock( PHB_AST_NODE pBlock, FILE * yyc, int iIndent );
static void hb_csEmitCallArgs( const char * szFunc, PHB_EXPR pParms, FILE * yyc );
static void hb_csBlockSig( PHB_EXPR pBlock, const char * szElem, int nElem,
                           const char ** aszHb, char * szFunc, HB_SIZE nSize );
static const char * hb_csRuntime( const char * szName );
static const char * hb_csSendRefKey( PHB_EXPR pObj, const char * szMethod,
                                     char * szBuf, HB_SIZE nBuf );
static const char * hb_csMethodKeyInChain( const char * szClass,
                                           const char * szMethod,
                                           char * szBuf, HB_SIZE nBuf );
static PHB_EXPR hb_csFunCallArgHead( PHB_EXPR pCall );
static HB_BOOL hb_csRowExists( const char * szKey );
static const char * hb_csClassMethodKey( const char * szClass,
                                         const char * szMethod,
                                         char * szBuf, HB_SIZE nBuf );
static HB_BOOL hb_csBlockUsesEnumMsg( PHB_AST_NODE pBlock, const char * szVar );
static HB_BOOL hb_csEmitEnumPairMsg( PHB_EXPR pExpr, FILE * yyc );
static void hb_csEmitForEachSource( PHB_EXPR pEnum, int iDir, FILE * yyc );
static HB_BOOL hb_csSendHasArgs( PHB_EXPR pExpr );
static void hb_csEmitIndent( FILE * yyc, int iIndent );
static const char * hb_csDowncastTo( const char * szTarget, PHB_EXPR pVal );

/* A declared array (`LOCAL a[3]`, `STATIC a[2][3]`, `PUBLIC a[n]`): every
   dimension, as Harbour allocates it, by HbRuntime.Array(), which builds
   the ragged List<dynamic> of NILs (a C# array took only the first
   dimension). pDim is the first dimension; the rest follow on pNext. */
static void hb_csEmitArrayNew( PHB_EXPR pDim, FILE * yyc )
{
   fprintf( yyc, "%s(", hb_csRuntime( "Array" ) );
   if( ! pDim )
      fprintf( yyc, "0" );
   for( ; pDim; pDim = pDim->pNext )
   {
      hb_csEmitExpr( pDim, yyc, HB_FALSE );
      if( pDim->pNext )
         fprintf( yyc, ", " );
   }
   fprintf( yyc, ")" );
}
static const char * hb_csTypeMap( const char * szHbType );
static const char * hb_csHbxCanon( const char * szName );
static const char * hb_csFuncModel( const char * szType );
static void hb_csEmitFunRefAs( const char * szModel, const char * szName, FILE * yyc );
static const char * hb_csLibraryClass( const char * szLib, char * szBuf, HB_SIZE nBuf );
static const char * hb_csFuncTabPrefix( const char * szName );
static const char * hb_csShimSlotType( const HB_REFPARAM * pP, char * szBuf,
                                       HB_SIZE nBuf );
static HB_BOOL hb_csIsFileMemvar( const char * szName );
static HB_BOOL hb_csIsFileStatic( const char * szName );
static const char * hb_csFileStaticType( const char * szName );

/* Track last source line for blank line preservation */
static int s_iLastLine = 0;
/* Source line of the statement currently being emitted. Updated at the
   top of every hb_csEmitNode so anything fired from inside an
   expression walk (e.g. W0018 extra-arg warnings) can attach a source
   coordinate. s_pCompCtx->currLine is stuck at end-of-file during
   codegen so it can't be used for this. */
static int s_iCurrentStmtLine = 0;
/* pComp pointer captured at hb_compGenCSharp entry so deeply-nested
   static emitters can call hb_compGenError without each having to
   accept a HB_COMP_DECL parameter. */
static PHB_COMP s_pCompCtx = NULL;
static PHB_AST_NODE s_pClassList = NULL;
static HB_BOOL s_fVoidFunc = HB_FALSE;  /* suppress return expr in void functions */
static const char * s_szRetHbType = NULL;  /* the function's return type, Harbour's
                                              name: a RETURN of its ancestor is cast */
static PHB_EXPR s_pWithObject = NULL;   /* current WITH OBJECT expression */
static PHB_REFTAB s_pRefTab = NULL;     /* by-ref parameter table for current run */
static char s_szCurrentFunc[ 256 ] = "";  /* keyed name of the function currently
                                             being emitted (e.g. "calculator::adjust"
                                             or "fred"). Used to look up nilable
                                             parameters when wrapping IF/IIF
                                             conditions. Empty when no function. */
static PHB_AST_NODE s_pCurrentFuncNode = NULL;  /* AST node of function currently
                                                   being emitted. Used for
                                                   case-insensitive local lookups
                                                   when resolving identifier
                                                   references the parser wrapped
                                                   as implicit memvar aliases. */
/* Boundary-defaulted parameters of the function being emitted: a strict
   value slot whose declared default is not a C# constant goes nullable
   at the boundary (`decimal? nIndex = null`) and is normalised into a
   strict local where the DEFAULT stood (`decimal nIndex_ = nIndex ??
   <expr>;`). From that statement on, every reference to the parameter
   emits the local's name instead — the alias is activated when the
   normalising statement is emitted, so an earlier reference still sees
   the nullable parameter and fails typed use, which is the right
   signal. See hb_csBoundaryParamDefault. */
#define HB_CS_MAX_PARAM_ALIAS 64
static struct
{
   const char * szName;
   char         szAlias[ 136 ];
   HB_BOOL      fActive;
} s_aParamAlias[ HB_CS_MAX_PARAM_ALIAS ];
static int s_iParamAliasCount = 0;

static void hb_csParamAliasReset( void )
{
   s_iParamAliasCount = 0;
}

static int hb_csParamAliasIdx( const char * szName )
{
   int i;
   for( i = 0; szName && i < s_iParamAliasCount; i++ )
      if( hb_stricmp( s_aParamAlias[ i ].szName, szName ) == 0 )
         return i;
   return -1;
}

/* The alias name for szName, registering it (inactive) on first use. */
static const char * hb_csParamAliasName( const char * szName )
{
   int i = hb_csParamAliasIdx( szName );
   if( i < 0 )
   {
      if( ! szName || s_iParamAliasCount >= HB_CS_MAX_PARAM_ALIAS )
         return szName;
      i = s_iParamAliasCount++;
      s_aParamAlias[ i ].szName  = szName;
      s_aParamAlias[ i ].fActive = HB_FALSE;
      hb_snprintf( s_aParamAlias[ i ].szAlias,
                   sizeof( s_aParamAlias[ i ].szAlias ), "%s_", szName );
   }
   return s_aParamAlias[ i ].szAlias;
}

static void hb_csParamAliasActivate( const char * szName )
{
   int i = hb_csParamAliasIdx( szName );
   if( i >= 0 )
      s_aParamAlias[ i ].fActive = HB_TRUE;
}

/* The active alias for szName, or NULL to emit the name itself. */
static const char * hb_csParamAliasLookup( const char * szName )
{
   int i = hb_csParamAliasIdx( szName );
   return i >= 0 && s_aParamAlias[ i ].fActive ? s_aParamAlias[ i ].szAlias : NULL;
}

static HB_BOOL s_fCurrentSpread = HB_FALSE;  /* the function/method being
                                              emitted was widened to `params
                                              dynamic[] hbva`: its params are
                                              dynamic locals, so a NIL guard
                                              on one is live, never lifted. */
static char s_szCurrentClass[ 128 ] = "";  /* class name of the method currently
                                              being emitted; "" for free functions.
                                              Lets `Self:classvar` emit `Class.var`
                                              instead of `this.var` (CS0176). */
static HB_BOOL s_fCurrentClassDynamic = HB_FALSE;  /* current class extends
                                              HbDynamicObject — a `Self:` access
                                              to an undeclared member routes
                                              through `((dynamic)this)`. */

/* File-scope STATIC var registry. Harbour STATIC vars are private to
   their declaring .prg file, but every generated .cs file merges into
   one `public static partial class Program`, so two files each
   declaring `STATIC aHex := {...}` produce a C# member collision.
   We collect the STATIC names once per emit and rewrite both the
   declaration and every reference to `<FileBase>_<VarName>`, which
   is file-unique by construction. Locals with the same name still
   win (handled in hb_csEmitExpr for HB_ET_VARIABLE). */
#define HB_CS_MAX_FILE_STATICS 256
static const char * s_pFileStatics[ HB_CS_MAX_FILE_STATICS ];
/* Parallel array — Harbour-side type name (NUMERIC/STRING/...) for each
   file-static, used by the assignment emitter to convert `:= NIL` to
   `= default` when the LHS is a value type. */
static const char * s_pFileStaticTypes[ HB_CS_MAX_FILE_STATICS ];
/* Parallel array — owning function name for STATICs declared inside a
   function body, NULL for file-scope STATICs (those declared before
   the first function, which the parser parks in the file-decl head).
   Harbour scopes a function-body STATIC to that function only; two
   functions each declaring `STATIC nCounter` are two variables. The
   owner feeds both lookup (a function resolves its own statics first,
   then file-scope ones) and the emitted field name
   (`<FileBase>_<Owner>_<Var>` vs `<FileBase>_<Var>`). */
static const char * s_pFileStaticOwners[ HB_CS_MAX_FILE_STATICS ];
static int s_iFileStaticCount = 0;
static char s_szFileBase[ 64 ] = "";
/* Scope for registry lookups: the function whose body is currently
   being walked or emitted; NULL = file level. Set by hb_csEmitFunc /
   hb_csEmitMethodBody and by the pre-pass walkers in
   hb_compGenCSharp. */
static const char * s_szStaticScope = NULL;
/* The file-decl head of ast.pFuncList — statics found in its body are
   file-scope. Captured at hb_compGenCSharp entry. */
static PHB_AST_NODE s_pFileDeclFunc = NULL;

/* Column at which a hash/array literal should place each top-level
   element when broken across lines. Zero means "stay on one line"
   (the historical behaviour and the only mode that's safe inside
   nested expression contexts where we don't track the running cut
   point). Set just before emitting a multi-line-eligible initializer
   (currently file-static class fields) and cleared right after, so
   incidental expression emits elsewhere are unaffected. */
static int s_iExprIndent = 0;
/* The level of the line being emitted (hb_csEmitIndent): a literal laid
   out over several lines where s_iExprIndent sets no column puts its
   braces there and its elements one level deeper (hb_csLiteralColumn). */
static int s_iLineIndent = 0;

static int hb_csLiteralColumn( void )
{
   return s_iLineIndent > 0 ? ( s_iLineIndent + 1 ) * 4 : 12;
}

/* A LOCAL's initialiser is written here first, so that its declaration
   can be `var` when the text is one `new` of the declared type
   (hb_csInitIsNewOf): a file beside the output, opened on first use and
   deleted when the output is closed. */
static FILE *  s_pScratch = NULL;
static char    s_szScratch[ HB_PATH_MAX ] = "";
static HB_BOOL s_fCapturing = HB_FALSE;

/* The scratch stream, emptied, to emit into; NULL inside another capture
   or where the scratch file cannot open */
static FILE * hb_csCaptureBegin( void )
{
   if( s_fCapturing || ! s_szScratch[ 0 ] )
      return NULL;
   if( ! s_pScratch )
   {
      s_pScratch = hb_fopen( s_szScratch, "w+b" );
      if( ! s_pScratch )
         return NULL;
   }
   rewind( s_pScratch );
   s_fCapturing = HB_TRUE;
   return s_pScratch;
}

/* What was emitted since hb_csCaptureBegin(), in memory the caller frees */
static char * hb_csCaptureEnd( void )
{
   char * szText;
   long   lLen;

   s_fCapturing = HB_FALSE;
   lLen = ftell( s_pScratch );
   if( lLen < 0 )
      lLen = 0;
   szText = ( char * ) hb_xgrab( ( HB_SIZE ) lLen + 1 );
   rewind( s_pScratch );
   lLen = ( long ) fread( szText, 1, ( size_t ) lLen, s_pScratch );
   szText[ lLen ] = '\0';
   return szText;
}

/* pExpr's C# as hb_csEmitExpr writes it, or NULL (hb_csCaptureBegin) */
static char * hb_csCaptureExpr( PHB_EXPR pExpr )
{
   FILE * pOut = hb_csCaptureBegin();

   if( ! pOut )
      return NULL;
   hb_csEmitExpr( pExpr, pOut, HB_FALSE );
   return hb_csCaptureEnd();
}

/* pNode's C# as hb_csEmitNode writes it at iIndent, or NULL */
static char * hb_csCaptureNode( PHB_AST_NODE pNode, int iIndent )
{
   FILE * pOut = hb_csCaptureBegin();

   if( ! pOut )
      return NULL;
   hb_csEmitNode( pNode, pOut, iIndent );
   return hb_csCaptureEnd();
}

static void hb_csScratchClose( void )
{
   if( s_pScratch )
   {
      fclose( s_pScratch );
      s_pScratch = NULL;
      remove( s_szScratch );
   }
   s_szScratch[ 0 ] = '\0';
}

/* Past the bracketed group that opens at p, its strings and characters
   skipped; NULL where it does not close */
static const char * hb_csSkipGroup( const char * p )
{
   int iDepth = 0;

   for( ; *p; p++ )
   {
      if( *p == '"' || *p == '\'' )
      {
         char cQuote = *p;
         for( p++; *p && *p != cQuote; p++ )
            if( *p == '\\' && p[ 1 ] )
               p++;
         if( ! *p )
            return NULL;
      }
      else if( *p == '(' || *p == '{' || *p == '[' )
         iDepth++;
      else if( ( *p == ')' || *p == '}' || *p == ']' ) && --iDepth == 0 )
         return p + 1;
   }
   return NULL;
}

/* Whether szInit is one `new` of szCsType and nothing more: `new T(…)`,
   `new T { … }` on one line or several, `new T(…) { … }`. `var` then
   declares the same type. A cast, a call on the new object (`new
   X().New()`) or a `new` of another type keeps the type written out. */
static HB_BOOL hb_csInitIsNewOf( const char * szInit, const char * szCsType )
{
   HB_SIZE nType = strlen( szCsType );
   const char * p;
   int iGroups = 0;

   if( strncmp( szInit, "new ", 4 ) != 0 ||
       strncmp( szInit + 4, szCsType, nType ) != 0 )
      return HB_FALSE;
   for( p = szInit + 4 + nType; ; iGroups++ )
   {
      while( *p == ' ' || *p == '\n' || *p == '\r' )
         p++;
      if( ! *p )
         return iGroups > 0;
      if( ! ( *p == '{' || ( *p == '(' && iGroups == 0 ) ) || iGroups == 2 )
         return HB_FALSE;
      p = hb_csSkipGroup( p );
      if( ! p )
         return HB_FALSE;
   }
}

/* The value a local of szCsType starts with when C# may read it before
   an assignment (Harbour's NIL), written out: 0 for a number, false for
   a logical, null for everything else the emitter declares (a string,
   `dynamic`, a collection, an array, an object). A date has no literal
   and is `default`, which is HbRuntime's empty date. */
static const char * hb_csDefaultValue( const char * szCsType )
{
   if( strcmp( szCsType, "decimal" ) == 0 || strcmp( szCsType, "long" ) == 0 )
      return "0";
   if( strcmp( szCsType, "bool" ) == 0 )
      return "false";
   if( strcmp( szCsType, "DateOnly" ) == 0 || strcmp( szCsType, "DateTime" ) == 0 )
      return "default";
   return "null";
}

/* C# key type an empty/key-less hash literal should emit with —
   pointed at the declared variable's key type around decl-init
   emission (see HB_ET_HASH). Default string. */
static const char * s_szHashKeyCs = "string";
/* The type a `{ … }` literal must take (plan C12): a record (`new X( … )`)
   or a FIXED array (`new X[] { … }`), set by the emitter of a declared
   slot — a local's or a static's initialiser, an assignment, a RETURN, an
   argument — for a literal only (hb_csExpectLiteral), read and cleared by
   HB_ET_ARRAY, which sets it again for each element that is a literal. */
static const char * s_szLiteralHbType = NULL;
/* The typed list an `Array( n )` about to be emitted is for
   (hb_csExpectLiteral), read and cleared by hb_csEmitExpr */
static const char * s_szArrayOfHbType = NULL;
/* The type an iif() about to be emitted goes into, for a literal in
   either of its values (hb_csExpectLiteral), read and cleared by HB_ET_IIF */
static const char * s_szIifHbType = NULL;

static const char * hb_csHashKeyCsFor( const char * szType )
{
   return hb_astHashKeyKind( szType ) == 'N' ? "long" : "string";
}

static const char * hb_csLocalTypeGet( const char * szName );
static HB_BOOL hb_csSendMemberIsInteger( PHB_EXPR pSend );

/* Writes into an INTEGER-typed variable need an (int) coercion for
   anything but an int literal: the classifier proved integral-ness in
   Harbour terms, but the C#-side types still disagree (Len() returns
   decimal). Reads need nothing — int widens implicitly. */
static HB_BOOL hb_csVarIsInteger( const char * szName );
static HB_BOOL hb_csExprIsCsIntegral( PHB_EXPR pExpr );

static HB_BOOL hb_csNeedsIntCast( PHB_EXPR pExpr )
{
   if( pExpr && pExpr->ExprType == HB_ET_NUMERIC &&
       pExpr->value.asNum.NumType == HB_ET_LONG )
      return HB_FALSE;

   /* an IIF is as integral as its two branches: a bit setter
      `IIF( lx, hb_bitOr( ... ), hb_bitAnd( ... ) )` returns long uncast
      (test119, test121) */
   if( pExpr && pExpr->ExprType == HB_ET_IIF && pExpr->value.asList.pExprList &&
       pExpr->value.asList.pExprList->pNext &&
       pExpr->value.asList.pExprList->pNext->pNext )
      return hb_csNeedsIntCast( pExpr->value.asList.pExprList->pNext ) ||
             hb_csNeedsIntCast( pExpr->value.asList.pExprList->pNext->pNext );

   /* a long already: an `i` name, a Pass 2.5 local, an integral static,
      a call returning long, integral arithmetic over those */
   if( pExpr && pExpr->ExprType == HB_ET_VARIABLE &&
       hb_csVarIsInteger( pExpr->value.asSymbol.name ) )
      return HB_FALSE;
   if( hb_csExprIsCsIntegral( pExpr ) )
      return HB_FALSE;

   /* An ORM def-class field access whose generated model property is
      already C# int needs no coercion either — `int n = oDept.nNo`
      is int = int. */
   if( pExpr && pExpr->ExprType == HB_ET_SEND &&
       pExpr->value.asMessage.szMessage &&
       pExpr->value.asMessage.pObject &&
       pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE )
   {
      const char * szRecvType = hb_csLocalTypeGet(
         pExpr->value.asMessage.pObject->value.asSymbol.name );
      if( szRecvType && hb_fieldTypesClassCanon( szRecvType ) )
      {
         const char * szCs = hb_fieldTypesMember( szRecvType,
            pExpr->value.asMessage.szMessage, NULL );
         if( szCs && ( hb_stricmp( szCs, "int" ) == 0 ||
                       hb_stricmp( szCs, "long" ) == 0 ) )
            return HB_FALSE;
      }
      /* declared-integral user-class member reads are already long */
      if( hb_csSendMemberIsInteger( pExpr ) )
         return HB_FALSE;
   }

   return HB_TRUE;
}

static HB_BOOL hb_csVarIsInteger( const char * szName )
{
   const char * szT = hb_csLocalTypeGet( szName );
   /* a file STATIC seeded from an integer define is `long` too */
   if( ! szT && hb_csIsFileStatic( szName ) )
      szT = hb_csFileStaticType( szName );
   return szT && hb_stricmp( szT, "INTEGER" ) == 0;
}

/* The assignment operators whose right side is written into the left:
   a decimal reaching an integral lvalue through any of them needs the
   (long) coercion. `/=` and `^=` stay out — they produce a fraction by
   construction and are the audit's business. */
static HB_BOOL hb_csIsIntWriteOp( int iType )
{
   return iType == HB_EO_ASSIGN || iType == HB_EO_PLUSEQ ||
          iType == HB_EO_MINUSEQ || iType == HB_EO_MULTEQ ||
          iType == HB_EO_MODEQ;
}

/* True when the current class declares szMember with a type that maps
   to C# int (source-side `as int` — the dialog-model convention).
   Writes into such members need the same (int) coercion as int locals. */
static HB_BOOL hb_csMemberIsInteger( const char * szMember );

/* Emit-side: does this expression have a C#-integral static type
   (int/long)? Drives the (decimal) cast that keeps `/` on Harbour
   float semantics — C# int/int truncates (7/2 == 3, Harbour 3.5).
   Errs in the safe direction: a wrong TRUE adds a harmless (decimal)
   cast to an already-decimal division; a wrong FALSE risks silent
   truncation, so every int source the emitter can produce is
   enumerated:
     - integer literals (C# infers int/long)
     - INTEGER-typed locals/statics (Pass 2.5)
     - int/long #define consts (defines map)
     - ORM def-class int/long fields (fieldtypes map)
     - `as int` members of the current class
     - a call or a method whose return is long: hbfuncs.tab's INTEGER
       rows (the hb_bit* family) and the program's own routines typed
       INTEGER (one returning an `i` local, a bit setter) — without
       this `hb_bitAnd( n, m ) / 2` and `GetFlagI( c ) / 2` divided as
       integers
     - +,-,*,%,unary over integral operands (C# int arithmetic stays
       int); / and ^ excluded — they emit decimal-producing forms. */
static const char * hb_csExprCsType( PHB_EXPR pExpr );
static const char * hb_csExprElemType( PHB_EXPR pArr );
static const char * hb_csExprHbType( PHB_EXPR pExpr );
static HB_BOOL hb_csIsRecordType( const char * szType );
static HB_BOOL hb_csIsShapeType( const char * szType );
static const char * hb_csShapeKeyName( const char * szKey );
static void hb_csExpectLiteral( const char * szHbType, PHB_EXPR pExpr );
static HB_BOOL hb_csCsTypeIs( const char * szCs, const char * szWant );
static const char * hb_csTypeParamList( PHB_AST_NODE pFunc, int nParams );

static HB_BOOL hb_csExprIsCsIntegral( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return HB_FALSE;
   switch( pExpr->ExprType )
   {
      case HB_ET_NUMERIC:
         return pExpr->value.asNum.NumType == HB_ET_LONG;

      case HB_ET_VARREF:   /* `@n` — the referent's own type */
      case HB_ET_VARIABLE:
      {
         const char * szName = pExpr->value.asSymbol.name;
         const char * szDefType;
         if( hb_csVarIsInteger( szName ) )
            return HB_TRUE;
         szDefType = hb_defineMapLookupType( szName );
         return szDefType && ( hb_stricmp( szDefType, "int" ) == 0 ||
                               hb_stricmp( szDefType, "long" ) == 0 );
      }

      case HB_ET_SEND:
         if( pExpr->value.asMessage.szMessage &&
             pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE )
         {
            PHB_EXPR pRecv = pExpr->value.asMessage.pObject;
            if( hb_stricmp( pRecv->value.asSymbol.name, "Self" ) == 0 )
               return hb_csMemberIsInteger(
                  pExpr->value.asMessage.szMessage );
            {
               const char * szRecvType =
                  hb_csLocalTypeGet( pRecv->value.asSymbol.name );
               if( szRecvType && hb_fieldTypesClassCanon( szRecvType ) )
               {
                  const char * szCs = hb_fieldTypesMember( szRecvType,
                     pExpr->value.asMessage.szMessage, NULL );
                  return szCs && ( strcmp( szCs, "int" ) == 0 ||
                                   strcmp( szCs, "long" ) == 0 );
               }
            }
            /* user-class members declared AS INTEGER */
            if( hb_csSendMemberIsInteger( pExpr ) )
               return HB_TRUE;
         }
         /* a method returning long, on any receiver the probe resolves */
         return hb_csCsTypeIs( hb_csExprCsType( pExpr ), "long" );

      case HB_ET_FUNCALL:
         return hb_csCsTypeIs( hb_csExprCsType( pExpr ), "long" );

      case HB_ET_ARRAYAT:   /* a record's field, a declared array's element */
      {
         const char * szT = hb_csExprHbType( pExpr );
         return szT && hb_stricmp( szT, "INTEGER" ) == 0;
      }

      case HB_EO_PLUS:
      case HB_EO_MINUS:
      case HB_EO_MULT:
      case HB_EO_MOD:
         return hb_csExprIsCsIntegral( pExpr->value.asOperator.pLeft ) &&
                hb_csExprIsCsIntegral( pExpr->value.asOperator.pRight );

      case HB_EO_NEGATE:
      case HB_EO_PREINC:
      case HB_EO_PREDEC:
      case HB_EO_POSTINC:
      case HB_EO_POSTDEC:
         return hb_csExprIsCsIntegral( pExpr->value.asOperator.pLeft );

      default:
         break;
   }
   /* Parenthesised single-element list */
   if( ( pExpr->ExprType == HB_ET_LIST ||
         pExpr->ExprType == HB_ET_ARGLIST ) &&
       pExpr->value.asList.pExprList &&
       ! pExpr->value.asList.pExprList->pNext )
      return hb_csExprIsCsIntegral( pExpr->value.asList.pExprList );
   return HB_FALSE;
}

static HB_BOOL hb_csSendMemberIsInteger( PHB_EXPR pSend )
{
   PHB_EXPR pRecv;
   const char * szCls;
   int iDepth;

   if( ! pSend || pSend->ExprType != HB_ET_SEND ||
       ! pSend->value.asMessage.szMessage )
      return HB_FALSE;
   pRecv = pSend->value.asMessage.pObject;
   if( ! pRecv )
      return HB_FALSE;
   /* a receiver that is itself a send (`::oTestOrmTable:nTestNo`,
      `oORMTables:oPLUTable:nNo`): the receiver probe's type of the
      whole send, a long field taking the same coercion */
   if( pRecv->ExprType != HB_ET_VARIABLE )
   {
      const char * szCs = hb_csExprCsType( pSend );
      return szCs && strcmp( szCs, "long" ) == 0;
   }
   if( hb_stricmp( pRecv->value.asSymbol.name, "Self" ) == 0 )
      return hb_csMemberIsInteger( pSend->value.asMessage.szMessage );
   szCls = hb_csLocalTypeGet( pRecv->value.asSymbol.name );
   if( ! szCls )
      return HB_FALSE;
   /* ORM def-class field (map, not reftab) — integral tokens are C#
      long, so a decimal write needs the same coercion as an AS INTEGER
      member (oClock.nClerkNo = nDecimalLocal). */
   if( hb_fieldTypesClassCanon( szCls ) )
   {
      const char * szCs = hb_fieldTypesMember( szCls,
         pSend->value.asMessage.szMessage, NULL );
      return szCs && ( hb_stricmp( szCs, "int" ) == 0 ||
                       hb_stricmp( szCs, "long" ) == 0 );
   }
   if( ! s_pRefTab || ! hb_refTabIsClass( s_pRefTab, szCls ) )
      return HB_FALSE;
   for( iDepth = 0; szCls && iDepth < 16; iDepth++ )
   {
      const char * szMT = hb_refTabReturnType( s_pRefTab,
         hb_refTabMethodKey( szCls, pSend->value.asMessage.szMessage ) );
      if( szMT )
         return hb_stricmp( szMT, "INTEGER" ) == 0;
      szCls = hb_refTabClassParent( s_pRefTab, szCls );
   }
   return HB_FALSE;
}

/* Find the registry slot szName resolves to under the current scope:
   a STATIC owned by the function being walked/emitted wins, then a
   file-scope STATIC (owner NULL). A function never sees another
   function's statics — that's the Harbour visibility rule this
   registry exists to reproduce. Returns -1 when not visible. */
static int hb_csFileStaticIdx( const char * szName )
{
   int i;
   if( ! szName || s_iFileStaticCount == 0 )
      return -1;
   if( s_szStaticScope )
   {
      for( i = 0; i < s_iFileStaticCount; i++ )
         if( s_pFileStaticOwners[ i ] &&
             hb_stricmp( s_pFileStaticOwners[ i ], s_szStaticScope ) == 0 &&
             hb_stricmp( s_pFileStatics[ i ], szName ) == 0 )
            return i;
   }
   for( i = 0; i < s_iFileStaticCount; i++ )
      if( ! s_pFileStaticOwners[ i ] &&
          hb_stricmp( s_pFileStatics[ i ], szName ) == 0 )
         return i;
   return -1;
}

static HB_BOOL hb_csIsFileStatic( const char * szName )
{
   return hb_csFileStaticIdx( szName ) >= 0;
}

/* Write slot i's C# field name into buf and return buf:
   `<FileBase>_<Owner>_<Var>` for a function-scope STATIC,
   `<FileBase>_<Var>` for a file-scope one. Uses the declaration-site
   casing (Harbour identifiers are case-insensitive; C# isn't). */
static const char * hb_csStaticFieldName( int i, char * buf, int nLen )
{
   if( s_pFileStaticOwners[ i ] )
      hb_snprintf( buf, nLen, "%s_%s_%s", s_szFileBase,
                   s_pFileStaticOwners[ i ], s_pFileStatics[ i ] );
   else
      hb_snprintf( buf, nLen, "%s_%s", s_szFileBase,
                   s_pFileStatics[ i ] );
   return buf;
}

/* Return the inferred Harbour-side type name for the file-static
   szName (NUMERIC, STRING, ARRAY, ...), or NULL if unknown / not
   a file-static / not registered with a type. */
static const char * hb_csFileStaticType( const char * szName )
{
   int i = hb_csFileStaticIdx( szName );
   return i >= 0 ? s_pFileStaticTypes[ i ] : NULL;
}

static HB_BOOL hb_csIsValueType( const char * szType )
{
   return szType && (
      hb_stricmp( szType, "NUMERIC"   ) == 0 ||
      hb_stricmp( szType, "INTEGER"   ) == 0 ||
      hb_stricmp( szType, "LOGICAL"   ) == 0 ||
      hb_stricmp( szType, "DATE"      ) == 0 ||
      hb_stricmp( szType, "TIMESTAMP" ) == 0 );
}

/* Register a STATIC under its owner (NULL = file scope). Dedup is per
   (owner, name): the collection passes walk every function's body more
   than once per emission, but two different functions declaring the
   same name are two distinct variables and get two slots. */
static void hb_csAddFileStatic( const char * szName, const char * szOwner )
{
   int i;
   if( ! szName || s_iFileStaticCount >= HB_CS_MAX_FILE_STATICS )
      return;
   for( i = 0; i < s_iFileStaticCount; i++ )
   {
      if( hb_stricmp( s_pFileStatics[ i ], szName ) != 0 )
         continue;
      if( ! s_pFileStaticOwners[ i ] && ! szOwner )
         return;
      if( s_pFileStaticOwners[ i ] && szOwner &&
          hb_stricmp( s_pFileStaticOwners[ i ], szOwner ) == 0 )
         return;
   }
   s_pFileStaticTypes[ s_iFileStaticCount ] = NULL;
   s_pFileStaticOwners[ s_iFileStaticCount ] = szOwner;
   s_pFileStatics[ s_iFileStaticCount++ ] = szName;
}

/* Record (or update) the inferred type for a previously-registered
   STATIC, resolved under the current scope. Tolerates being called
   before the name was added — silently no-ops in that case. */
static void hb_csSetFileStaticType( const char * szName, const char * szType )
{
   int i = hb_csFileStaticIdx( szName );
   if( i >= 0 )
      s_pFileStaticTypes[ i ] = szType;
}

/* Per-function local-variable types, recorded as each LOCAL/STATIC
   declaration is emitted (the Harbour-side type that drove the C#
   declaration: szAlias if propagated, else hb_astInferType). The
   ref-shim decision consults this so it compares an @arg against the
   variable's *real* emitted type rather than a Hungarian prefix that
   can disagree (a `c3rdParty` whose digit defeats prefix detection, an
   `aRCFlag` static that is actually `dynamic`). Stored pointers are
   AST/literal-owned and stable for the whole emit; reset per function. */
#define HB_CS_MAX_LOCALS 1024
static const char * s_pLocalNames[ HB_CS_MAX_LOCALS ];
static const char * s_pLocalTypes[ HB_CS_MAX_LOCALS ];
static int s_iLocalCount = 0;

static void hb_csLocalTypeReset( void )
{
   s_iLocalCount = 0;
}

static void hb_csLocalTypeSet( const char * szName, const char * szType )
{
   int i;
   if( ! szName || ! szType )
      return;
   for( i = 0; i < s_iLocalCount; i++ )
      if( hb_stricmp( s_pLocalNames[ i ], szName ) == 0 )
      {
         s_pLocalTypes[ i ] = szType;   /* last declaration wins */
         return;
      }
   if( s_iLocalCount >= HB_CS_MAX_LOCALS )
      return;
   s_pLocalNames[ s_iLocalCount ] = szName;
   s_pLocalTypes[ s_iLocalCount++ ] = szType;
}

/* The codeblock parameters in scope where an expression is being emitted:
   `{|nX| ... }` is a lambda whose `nX` a bare member name would bind to.
   Pushed and popped around each codeblock (HB_ET_CODEBLOCK), with each
   parameter's type: what its name says, else the element type of the
   declared array an AScan / AEval / ASort it is handed to scans, else
   none (USUAL, `dynamic`). */
#define HB_CS_MAXCBSCOPE  32
#define HB_CS_MAXCBPARAMS 8
static PHB_CBVAR    s_apCbScope[ HB_CS_MAXCBSCOPE ];
static const char * s_aszCbType[ HB_CS_MAXCBSCOPE ][ HB_CS_MAXCBPARAMS ];
static int          s_iCbScope = 0;

/* Set by hb_csEmitCallArgs for the codeblock argument it is about to emit:
   the element type of the array it scans and how many of its leading
   parameters take an element (AScan / AEval 1, ASort 2); taken and
   cleared by HB_ET_CODEBLOCK, so a block nested in it does not inherit
   it. */
static const char * s_szCbElemType = NULL;
static int          s_nCbElemParams = 0;

/* A codeblock parameter in scope, the innermost block first: its type,
   USUAL when it has none, or NULL when szName is no block parameter. It
   comes before the routine's locals, whose names it hides in the lambda. */
static const char * hb_csCbParamType( const char * szName )
{
   int i = ( s_iCbScope < HB_CS_MAXCBSCOPE ? s_iCbScope : HB_CS_MAXCBSCOPE ) - 1;
   for( ; i >= 0; i-- )
   {
      PHB_CBVAR pVar;
      int j = 0;
      for( pVar = s_apCbScope[ i ]; pVar; pVar = pVar->pNext, j++ )
         if( pVar->szName && hb_stricmp( pVar->szName, szName ) == 0 )
         {
            const char * szType = j < HB_CS_MAXCBPARAMS ? s_aszCbType[ i ][ j ] : NULL;
            return szType ? szType : "USUAL";
         }
   }
   return NULL;
}

static const char * hb_csLocalTypeGet( const char * szName )
{
   int i;
   const char * szCb;
   if( ! szName )
      return NULL;
   if( ( szCb = hb_csCbParamType( szName ) ) != NULL )
      return szCb;
   for( i = 0; i < s_iLocalCount; i++ )
      if( hb_stricmp( s_pLocalNames[ i ], szName ) == 0 )
         return s_pLocalTypes[ i ];
   return NULL;
}

/* The Harbour-side type of an @arg variable at a call site, resolved the
   way the variable was actually emitted: a function local/static first,
   then a file-static (untyped → USUAL, i.e. `dynamic`), then a parameter
   of the current function, and only as a last resort the Hungarian-prefix
   guess. */
static const char * hb_csArgVarType( const char * szName )
{
   const char * szType = hb_csLocalTypeGet( szName );
   if( szType )
      return szType;
   if( hb_csIsFileStatic( szName ) )
   {
      szType = hb_csFileStaticType( szName );
      return szType ? szType : "USUAL";
   }
   if( szName && s_szCurrentFunc[ 0 ] && s_pRefTab )
   {
      int n = hb_refTabParamCount( s_pRefTab, s_szCurrentFunc );
      int i;
      for( i = 0; i < n; i++ )
      {
         const HB_REFPARAM * pP =
            hb_refTabParam( s_pRefTab, s_szCurrentFunc, i );
         if( pP && pP->szName && hb_stricmp( pP->szName, szName ) == 0 )
            return pP->szType ? pP->szType : "USUAL";
      }
   }
   /* A PUBLIC is its class when its name names one (`oHWFlags`, an
      HWFlags: hb_csPublicFieldType), else runtime-typed, `dynamic`
      whatever its Hungarian prefix, as a file MEMVAR always is. */
   if( szName && s_pRefTab && hb_refTabIsPublic( s_pRefTab, szName ) )
   {
      const char * szClass = hb_astObjectNameClass( s_pRefTab, szName );
      return szClass ? szClass : "USUAL";
   }
   if( hb_csIsFileMemvar( szName ) )
      return "USUAL";
   return hb_astInferType( szName, NULL );
}

/* File-scope MEMVAR declarations. Harbour memvars are globally visible
   at runtime, but the MEMVAR declaration itself is per-file — it tells
   THIS file's compiler to treat bare references to the name as memvar
   accesses. We mirror the file-static pattern: each file's MEMVAR is
   hoisted to a `public static dynamic <filebase>_<name>;` field under
   the merged partial class Program, and references inside the file
   get rewritten to the mangled name. Cross-file sharing is sacrificed
   to avoid CS0102 duplicate-member errors when two files both declare
   MEMVAR <name>. PUBLIC / PRIVATE inside a function body, when the name
   appears in this registry, emits as an assignment to the class field
   instead of a local variable declaration. */
#define HB_CS_MAX_FILE_MEMVARS 256
static const char * s_pFileMemvars[ HB_CS_MAX_FILE_MEMVARS ];
static int s_iFileMemvarCount = 0;

/* File-scope STATIC function registry. Harbour `STATIC FUNCTION foo`
   and `STATIC PROCEDURE foo` are file-private — callable only from the
   same .prg. The transpiler merges every standalone function into one
   `public static partial class Program`, so two files each declaring
   `STATIC FUNCTION Helper()` collide (CS0111). Same mechanism as for
   STATIC vars: collect the STATIC function names once, rewrite both
   the declaration and every intra-file call site to
   `<FileBase>_<FuncName>`, file-unique by construction. */
#define HB_CS_MAX_FILE_STATIC_FUNCS 256
static const char * s_pFileStaticFuncs[ HB_CS_MAX_FILE_STATIC_FUNCS ];
static int s_iFileStaticFuncCount = 0;

static HB_BOOL hb_csIsFileStaticFunc( const char * szName )
{
   int i;
   if( ! szName || s_iFileStaticFuncCount == 0 )
      return HB_FALSE;
   for( i = 0; i < s_iFileStaticFuncCount; i++ )
      if( hb_stricmp( s_pFileStaticFuncs[ i ], szName ) == 0 )
         return HB_TRUE;
   return HB_FALSE;
}

static void hb_csAddFileStaticFunc( const char * szName )
{
   if( ! szName || s_iFileStaticFuncCount >= HB_CS_MAX_FILE_STATIC_FUNCS )
      return;
   if( hb_csIsFileStaticFunc( szName ) )
      return;
   s_pFileStaticFuncs[ s_iFileStaticFuncCount++ ] = szName;
}

/* Return the mangled name `<FileBase>_<szName>` in a caller-supplied
   buffer when szName is a STATIC function in this file; otherwise
   return szName unchanged. The mangle uses the declaration-site
   casing so call sites with drifted case (MyDBUSEAREA vs MyDBUseArea
   for one declared STATIC FUNCTION) collapse to a single C# name. */
static const char * hb_csMangleStaticFunc( const char * szName,
                                           char * szBuf, size_t nBufSize )
{
   if( hb_csIsFileStaticFunc( szName ) && s_szFileBase[ 0 ] )
   {
      const char * szCanon = szName;
      int i;
      for( i = 0; i < s_iFileStaticFuncCount; i++ )
         if( hb_stricmp( s_pFileStaticFuncs[ i ], szName ) == 0 )
         {
            szCanon = s_pFileStaticFuncs[ i ];
            break;
         }
      hb_snprintf( szBuf, nBufSize, "%s_%s", s_szFileBase, szCanon );
      return szBuf;
   }
   return szName;
}

/* Report an unsupported-construct warning without failing the file.
   Prints to stderr with a `warning:` prefix that gen-cs.sh's failure
   gate (grep for `Error E[0-9]+`) deliberately doesn't match — we
   want the partial .cs kept so every function/class defined in the
   file is still available to downstream callers. The unsupported
   expression itself lands as a `default` placeholder; executing that
   path at runtime will misbehave, but most of these constructs live
   in rarely-taken branches. */
static void hb_csWarnUnsupported( const char * szDesc )
{
   if( s_pCompCtx )
   {
      /* s_iCurrentStmtLine, NOT s_pCompCtx->currLine: the parser's
         counter is frozen near end-of-file by the time codegen runs,
         so warnings pointed at meaningless lines (kpprt's comma-op
         reported the tail of an unrelated function). */
      fprintf( stderr, "hbtranspiler: %s(%d): warning W0016  Unsupported construct '%s'\n",
               s_pCompCtx->currModule
                  ? hb_strCollapsePath( s_pCompCtx->currModule ) : "?",
               s_iCurrentStmtLine > 0
                  ? s_iCurrentStmtLine : s_pCompCtx->currLine,
               szDesc ? szDesc : "?" );
   }
}

/* Warn when szFunc is a known user function with ref parameters and
   the call passes a non-@ argument at a position reftab marks as
   by-ref. Harbour's by-ref convention marker in the declaration
   (the @-prefix-in-a-comment form) is documentation only; the
   caller's `@` is what actually enables mutation, and Harbour
   silently copy-passes when the caller omits it. C# is stricter:
   once any caller uses `@` (putting the param in the reftab's ref
   bitmap, which the emitter renders as `ref T`), every call site
   must pass with `ref`. Non-`@` callers then fail CS1620 "Argument
   N must be passed with the 'ref' keyword". The warning gives the
   user a per-call-site punch list keyed on the original .prg
   coordinates; fixing either the declaration (drop the convention
   marker) or adding `@` at the call site clears the C# error. */
static void hb_csWarnMissingRef( const char * szFunc, PHB_EXPR pParms )
{
   int iDeclared;
   PHB_EXPR pHead;
   PHB_EXPR pItem;
   int iPos = 0;
   int iFirstMissing = -1;   /* earliest ref slot passed without @ */

   if( ! szFunc || ! s_pRefTab || ! pParms )
      return;
   iDeclared = hb_refTabParamCount( s_pRefTab, szFunc );
   if( iDeclared <= 0 )
      return;
   if( hb_refTabIsVariadic( s_pRefTab, szFunc ) ||
       hb_refTabIsCalledVarargs( s_pRefTab, szFunc ) )
      return;  /* spread callees don't have positional ref slots */

   if( pParms->ExprType == HB_ET_LIST ||
       pParms->ExprType == HB_ET_ARGLIST ||
       pParms->ExprType == HB_ET_MACROARGLIST )
      pHead = pParms->value.asList.pExprList;
   else
      pHead = pParms;

   for( pItem = pHead; pItem; pItem = pItem->pNext, iPos++ )
   {
      if( pItem->ExprType == HB_ET_NONE )
         continue;
      if( iPos >= iDeclared )
         break;
      if( ! hb_refTabIsRef( s_pRefTab, szFunc, iPos ) )
         continue;
      /* Caller wrote `@var` when the arg is HB_ET_VARREF; an lvalue
         that decays to by-ref arrives as HB_ET_REFERENCE. Either
         satisfies the ref requirement. */
      if( pItem->ExprType == HB_ET_VARREF ||
          pItem->ExprType == HB_ET_REFERENCE )
         continue;
      /* Only warn when `@` was POSSIBLE: a bare variable could have
         been passed by-ref and wasn't — the lost-result shape worth
         flagging (SockClose(pSock) leaving a dangling handle). A
         literal or computed expression (`Tax(..., 0)`) cannot take
         `@` at all — that is the intentional-discard idiom for an
         optional out-parameter, not a bug. */
      if( pItem->ExprType != HB_ET_VARIABLE )
         continue;
      /* A call-site `@` by-value marker on this argument (the mirror of
         the declaration-site out-param marker) says the by-value pass is
         deliberate — honour it and stay silent. */
      if( pItem->value.asSymbol.flags & HB_EXPRFLAG_BYREFSKIP )
         continue;
      if( iFirstMissing < 0 )
         iFirstMissing = iPos;
   }

   /* One warning per call site — the first missing position is
      enough to locate the bug; chasing every offending position in
      the same call would bloat the log without telling the user
      anything new (fixing one usually means re-checking the rest
      of the call anyway). */
   if( iFirstMissing >= 0 && s_pCompCtx )
      fprintf( stderr,
               "hbtranspiler: %s(%d): warning W0020  "
               "Call to '%s' omits '@' on ref parameter #%d\n",
               s_pCompCtx->currModule
                  ? hb_strCollapsePath( s_pCompCtx->currModule ) : "?",
               s_iCurrentStmtLine, szFunc, iFirstMissing + 1 );
}

/* The C# type of a PUBLIC's field on the owning .prg's Program partial.
   A name that names a class (`oHWFlags` with CLASS HWFlags; test157) is
   that class, as a local so named is typed, so
   every file's reads of its members are static. The sized form (`PUBLIC
   name[size]`) is `List<dynamic>`, which cross-file callers pass by
   reference to callees declared `ref List<dynamic>` (LoadAFlag's shape);
   any other PUBLIC is `dynamic`: its value is whatever its writers put
   there, and only the name is evidence. The allocation (`HbRuntime.Array(N)`,
   `new X()`) happens at the source's PUBLIC statement — see HB_AST_PUBLIC
   emission. */
static const char * hb_csPublicFieldType( const char * szName, HB_BOOL fArrayDim )
{
   const char * szClass = ( ! fArrayDim && s_pRefTab ) ?
      hb_astObjectNameClass( s_pRefTab, szName ) : NULL;
   if( szClass )
      return hb_csTypeMap( szClass );
   return fArrayDim ? "List<dynamic>" : "dynamic";
}

static HB_BOOL hb_csIsFileMemvar( const char * szName )
{
   int i;
   if( ! szName || s_iFileMemvarCount == 0 )
      return HB_FALSE;
   for( i = 0; i < s_iFileMemvarCount; i++ )
      if( hb_stricmp( s_pFileMemvars[ i ], szName ) == 0 )
         return HB_TRUE;
   return HB_FALSE;
}

/* Declaration-site casing for a file-scope MEMVAR — Harbour names are
   case-insensitive, C# isn't, so drifted-case references collapse
   onto the declared spelling (same rationale as the STATIC registry's
   hb_csStaticFieldName). */
static const char * hb_csFileMemvarCanon( const char * szName )
{
   int i;
   if( ! szName )
      return szName;
   for( i = 0; i < s_iFileMemvarCount; i++ )
      if( hb_stricmp( s_pFileMemvars[ i ], szName ) == 0 )
         return s_pFileMemvars[ i ];
   return szName;
}

static void hb_csAddFileMemvar( const char * szName )
{
   if( ! szName || s_iFileMemvarCount >= HB_CS_MAX_FILE_MEMVARS )
      return;
   if( hb_csIsFileMemvar( szName ) )
      return;
   s_pFileMemvars[ s_iFileMemvarCount++ ] = szName;
}

/* The Program-partial field of each PUBLIC a statement declares, the
   statement itself or one nested in it (`IF Type( "oX" ) != "O"` /
   `PUBLIC oX := X():New()`): a PUBLIC is a field wherever in its routine
   it stands, as the reftab registers it wherever it stands. Emitted only
   by the registered owner (first file to declare wins), in the source's
   case so references in this file and across files resolve; deduped per
   file via hb_csIsFileMemvar (PUBLIC and MEMVAR never want two fields
   for the same name). The field's type: the class the name names,
   `List<dynamic>` for the sized form, else `dynamic`
   (hb_csPublicFieldType). The runtime allocation is still emitted at the
   PUBLIC statement site. */
static void hb_csEmitPublicFields( PHB_AST_NODE pNode, FILE * yyc )
{
   PHB_AST_NODE p;

   if( ! pNode )
      return;

   switch( pNode->type )
   {
      case HB_AST_PUBLIC:
      {
         const char * szPName = pNode->value.asVar.szName;
         if( s_pRefTab && szPName && ! hb_csIsFileMemvar( szPName ) )
         {
            const char * szPublicOwner = hb_refTabPublicOwner( s_pRefTab, szPName );
            if( szPublicOwner && s_szFileBase &&
                hb_stricmp( szPublicOwner, s_szFileBase ) == 0 )
            {
               HB_BOOL fArr = pNode->value.asVar.fArrayDim;
               hb_csAddFileMemvar( szPName );
               hb_csEmitIndent( yyc, 1 );
               fprintf( yyc, "public static %s %s;\n",
                        hb_csPublicFieldType( szPName, fArr ), szPName );
            }
         }
         break;
      }
      case HB_AST_BLOCK:
         for( p = pNode->value.asBlock.pFirst; p; p = p->pNext )
            hb_csEmitPublicFields( p, yyc );
         break;
      case HB_AST_IF:
         hb_csEmitPublicFields( pNode->value.asIf.pThen, yyc );
         for( p = pNode->value.asIf.pElseIfs; p; p = p->pNext )
            hb_csEmitPublicFields( p->value.asElseIf.pBody, yyc );
         hb_csEmitPublicFields( pNode->value.asIf.pElse, yyc );
         break;
      case HB_AST_DOWHILE:
         hb_csEmitPublicFields( pNode->value.asWhile.pBody, yyc );
         break;
      case HB_AST_FOR:
         hb_csEmitPublicFields( pNode->value.asFor.pBody, yyc );
         break;
      case HB_AST_FOREACH:
         hb_csEmitPublicFields( pNode->value.asForEach.pBody, yyc );
         break;
      case HB_AST_DOCASE:
         for( p = pNode->value.asDoCase.pCases; p; p = p->pNext )
            hb_csEmitPublicFields( p->value.asCase.pBody, yyc );
         hb_csEmitPublicFields( pNode->value.asDoCase.pOtherwise, yyc );
         break;
      case HB_AST_SWITCH:
         for( p = pNode->value.asSwitch.pCases; p; p = p->pNext )
            hb_csEmitPublicFields( p->value.asCase.pBody, yyc );
         hb_csEmitPublicFields( pNode->value.asSwitch.pDefault, yyc );
         break;
      case HB_AST_BEGINSEQ:
         hb_csEmitPublicFields( pNode->value.asSeq.pBody, yyc );
         hb_csEmitPublicFields( pNode->value.asSeq.pRecover, yyc );
         hb_csEmitPublicFields( pNode->value.asSeq.pAlways, yyc );
         break;
      case HB_AST_WITHOBJECT:
         hb_csEmitPublicFields( pNode->value.asWithObj.pBody, yyc );
         break;
      default:
         break;
   }
}

static void hb_csResetFileStatics( void )
{
   s_iFileStaticCount = 0;
   s_szStaticScope = NULL;
   s_pFileDeclFunc = NULL;
   s_iFileStaticFuncCount = 0;
   s_iFileMemvarCount = 0;
   s_szFileBase[ 0 ] = '\0';
}

/* Walk the current function's parameter+local list for a case-insensitive
   name match. Returns the canonical (declared) name if found, or NULL.
   Harbour's local lookup is case-insensitive at the language level but the
   parser stores only the first-seen casing, so typo'd references like
   `aRetval` against a local declared `aRetVal` get auto-wrapped as implicit
   memvars. This helper lets the C# emitter unwrap that case at emit time. */
static const char * hb_csResolveLocal( const char * szName )
{
   PHB_HVAR pVar;
   if( ! szName || ! s_pCurrentFuncNode )
      return NULL;
   pVar = s_pCurrentFuncNode->value.asFunc.pParams;
   while( pVar )
   {
      if( pVar->szName && hb_stricmp( pVar->szName, szName ) == 0 )
         return pVar->szName;
      pVar = pVar->pNext;
   }
   return NULL;
}

static HB_BOOL hb_csIsMethodLocal( const char * szName );

/* A member of the class being emitted is written bare (`nCount`, not
   `this.nCount`) unless the bare name would mean something else in C#
   here: a parameter or local of the method, a codeblock parameter in
   scope, a PUBLIC or a file MEMVAR (both are referenced bare). Then it
   keeps `this.` (Alex: `this.` only where it disambiguates). */
static HB_BOOL hb_csMemberNeedsThis( const char * szName )
{
   int i;
   if( ! szName || hb_csResolveLocal( szName ) || hb_csIsMethodLocal( szName ) )
      return HB_TRUE;
   for( i = 0; i < s_iCbScope && i < HB_CS_MAXCBSCOPE; i++ )
   {
      PHB_CBVAR pVar;
      for( pVar = s_apCbScope[ i ]; pVar; pVar = pVar->pNext )
         if( pVar->szName && hb_stricmp( pVar->szName, szName ) == 0 )
            return HB_TRUE;
   }
   if( s_pRefTab && hb_refTabIsPublic( s_pRefTab, szName ) )
      return HB_TRUE;
   return hb_csIsFileMemvar( szName );
}

/* True if szName is declared as a method-level local (HB_AST_LOCAL) in
   the current function body. Used by HB_AST_FOREACH emit to detect the
   shadow case where a loop variable reuses an already-declared local —
   in which case the foreach must rename its inner iterator and assign
   to the outer. The function body is an HB_AST_BLOCK wrapping the
   statement list via pFirst. */
static HB_BOOL hb_csIsMethodLocal( const char * szName )
{
   PHB_AST_NODE pNode;
   if( ! szName || ! s_pCurrentFuncNode )
      return HB_FALSE;
   pNode = s_pCurrentFuncNode->value.asFunc.pBody;
   if( pNode && pNode->type == HB_AST_BLOCK )
      pNode = pNode->value.asBlock.pFirst;
   while( pNode )
   {
      if( pNode->type == HB_AST_LOCAL &&
          pNode->value.asVar.szName &&
          hb_stricmp( pNode->value.asVar.szName, szName ) == 0 )
         return HB_TRUE;
      pNode = pNode->pNext;
   }
   return HB_FALSE;
}

/* Returns HB_TRUE if pExpr is a "naked" boolean condition that needs
   wrapping with `== true` for C# to accept it. The case we care about
   is a single nilable parameter (from the active function) used as a
   condition: in Harbour `IF lFlag` is fine even when lFlag is NIL,
   but in C# `if (lFlag)` doesn't compile if lFlag is `bool?`.

   We unwrap a one-element HB_ET_LIST first because the parser wraps
   conditions in lists. The inner expression must be HB_ET_VARIABLE
   referring to a parameter that hbreftab has marked nilable. */
static HB_BOOL hb_csConditionNeedsBoolUnwrap( PHB_EXPR pExpr )
{
   const char * szName;
   const HB_REFPARAM * pP;
   int i;
   int nParams;

   if( ! pExpr || ! s_szCurrentFunc[ 0 ] || ! s_pRefTab )
      return HB_FALSE;

   /* Peel single-element list wrappers (defensive — the strip pass
      should have left these alone already, but be safe). */
   while( ( pExpr->ExprType == HB_ET_LIST ||
            pExpr->ExprType == HB_ET_ARGLIST ) &&
          pExpr->value.asList.pExprList &&
          ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;

   if( pExpr->ExprType != HB_ET_VARIABLE )
      return HB_FALSE;

   szName = pExpr->value.asSymbol.name;
   if( ! szName )
      return HB_FALSE;

   /* Look up in the active function's parameter list for a nilable
      slot whose name matches. */
   nParams = hb_refTabParamCount( s_pRefTab, s_szCurrentFunc );
   for( i = 0; i < nParams; i++ )
   {
      pP = hb_refTabParam( s_pRefTab, s_szCurrentFunc, i );
      if( pP && pP->szName && hb_stricmp( pP->szName, szName ) == 0 )
         return pP->fNilable;
   }
   return HB_FALSE;
}

/* ---- Declared parameter defaults ----

   `DEFAULT p TO v` (common.ch expands it to `IF p == NIL ; p := v ; END`)
   and `hb_default(@p, v)` are Harbour's optional-parameter idiom. On a
   nilable slot the emitted guard works as written (`T? p = null`). On a
   strict value slot — n/l/d/t Hungarian, which hb_refTabSetNilable keeps
   non-nullable by design — `p` can never be null in C#, so the guard is
   dead (CS0472 / CS8073) and an omitted argument silently arrives as
   `default` (false, 0, 0001-01-01) where Harbour gives v. When v is a
   C# constant the default belongs on the declaration instead:
   `bool lKeepChange = true`. The guard is then dropped from the body
   and the short overload forwards the same constant. Non-constant
   defaults (`date()`, a GetFlag() call) are left alone: the guard stays
   and still warns, which is the correct signal that the slot needs a
   source decision. */

static HB_BOOL hb_csIsFileStatic( const char * szName );

/* True when pExpr emits as a C# constant expression — what a parameter
   default may be. Strings are excluded on purpose: a value slot never
   legitimately defaults to one. */
static HB_BOOL hb_csIsCsConstExpr( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return HB_FALSE;
   switch( pExpr->ExprType )
   {
      case HB_ET_LOGICAL:
      case HB_ET_NUMERIC:
         return HB_TRUE;
      case HB_EO_NEGATE:
         return pExpr->value.asOperator.pLeft &&
                pExpr->value.asOperator.pLeft->ExprType == HB_ET_NUMERIC;
      case HB_ET_VARIABLE:
      {
         /* A `#define` the defines map qualifies to a `<Name>Const`
            member, which is a C# const. Same precedence as the
            HB_ET_VARIABLE emit: anything that resolves earlier (a
            local, a PUBLIC, a file STATIC / MEMVAR) is not a define. */
         const char * szName  = pExpr->value.asSymbol.name;
         const char * szCanon = NULL;
         return szName &&
                ! hb_csResolveLocal( szName ) &&
                ! ( s_pRefTab && hb_refTabIsPublic( s_pRefTab, szName ) ) &&
                ! hb_csIsFileStatic( szName ) &&
                ! hb_csIsFileMemvar( szName ) &&
                hb_defineMapLookupCanon( szName, &szCanon ) != NULL;
      }
      default:
         break;
   }
   return HB_FALSE;
}

/* Slot type as the signature emits it: the reftab's refined type unless
   USUAL, else Hungarian inference. */
static const char * hb_csSlotTypeName( const char * szFnKey, int iPos,
                                       const char * szParam )
{
   const HB_REFPARAM * pP = hb_refTabParam( s_pRefTab, szFnKey, iPos );
   if( pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
      return pP->szType;
   return hb_astInferType( szParam, NULL );
}

/* The declared default for slot iPos of function/method szFnKey (its AST
   node pFunc), or NULL when there is none: the slot must be a strict
   value slot (non-nilable, value-typed in C#), and a declared default
   must sit among the body's TOP-LEVEL statements — one nested in an IF
   is conditional and stays where it is. First match wins; the statement
   comes back through ppStmt so the emitter can recognise it by
   identity. */
static PHB_EXPR hb_csDeclaredParamDefault( PHB_AST_NODE pFunc,
                                           const char * szFnKey, int iPos,
                                           const char * szParam,
                                           PHB_AST_NODE * ppStmt )
{
   PHB_AST_NODE pStmt;

   if( ppStmt )
      *ppStmt = NULL;
   if( ! pFunc || ! szFnKey || ! szParam || ! s_pRefTab ||
       hb_refTabIsNilable( s_pRefTab, szFnKey, iPos ) ||
       ! hb_csIsValueType( hb_csSlotTypeName( szFnKey, iPos, szParam ) ) )
      return NULL;

   pStmt = pFunc->value.asFunc.pBody;
   if( pStmt && pStmt->type == HB_AST_BLOCK )
      pStmt = pStmt->value.asBlock.pFirst;
   for( ; pStmt; pStmt = pStmt->pNext )
   {
      const char * szName = NULL;
      PHB_EXPR pVal = hb_refTabStmtDeclaredDefault( pStmt, &szName );
      if( pVal && szName && hb_stricmp( szName, szParam ) == 0 )
      {
         if( ppStmt )
            *ppStmt = pStmt;
         return pVal;
      }
   }
   return NULL;
}

/* Index of the last by-ref slot of szFnKey, -1 when it has none. A
   by-value slot at or before it cannot carry a C# default (a `ref`
   parameter cannot be omitted, so nothing before it can be either). */
static int hb_csLastRefSlot( const char * szFnKey )
{
   int i, iLast = -1;
   int n = hb_refTabParamCount( s_pRefTab, szFnKey );
   for( i = 0; i < n; i++ )
      if( hb_refTabIsRef( s_pRefTab, szFnKey, i ) )
         iLast = i;
   return iLast;
}

/* A constant declared default that can live on the declaration as
   `= <const>` — the slot sits after the last by-ref parameter — or on a
   by-ref slot, where only the short overload's forwarded storage can
   carry it. The guard is dropped either way. */
static PHB_EXPR hb_csLiftedParamDefault( PHB_AST_NODE pFunc,
                                         const char * szFnKey, int iPos,
                                         const char * szParam )
{
   PHB_EXPR pVal = hb_csDeclaredParamDefault( pFunc, szFnKey, iPos, szParam,
                                              NULL );
   if( ! pVal || ! hb_csIsCsConstExpr( pVal ) )
      return NULL;
   return ( hb_refTabIsRef( s_pRefTab, szFnKey, iPos ) ||
            iPos > hb_csLastRefSlot( szFnKey ) ) ? pVal : NULL;
}

/* A declared default on a by-value slot that cannot be a C# default —
   the value is not a constant, or the slot sits at or before the last
   by-ref parameter: nullable at the boundary, normalised into a strict
   local where the DEFAULT stands (see the alias table above). Callers
   that omit such a slot pad null; they see it through the reftab's `D`
   flag. A by-ref slot cannot take the nullable boundary — the caller's
   variable would have to be `T?` too — so its guard stays as written. */
static PHB_EXPR hb_csBoundaryParamDefault( PHB_AST_NODE pFunc,
                                           const char * szFnKey, int iPos,
                                           const char * szParam )
{
   PHB_EXPR pVal;

   if( ! s_pRefTab || hb_refTabIsRef( s_pRefTab, szFnKey, iPos ) )
      return NULL;
   pVal = hb_csDeclaredParamDefault( pFunc, szFnKey, iPos, szParam, NULL );
   if( ! pVal )
      return NULL;
   return ( ! hb_csIsCsConstExpr( pVal ) ||
            iPos <= hb_csLastRefSlot( szFnKey ) ) ? pVal : NULL;
}

/* What pStmt is to the current function: 0 = an ordinary statement,
   1 = a lifted constant default (nothing to emit), 2 = a boundary
   default (emit the normalising local). Identity against the first
   top-level declared default keeps a nested or repeated copy of the
   same guard — a different node — where it is. */
static int hb_csStmtDefaultKind( PHB_AST_NODE pStmt, const char ** pszParam,
                                 PHB_EXPR * ppVal, const char ** pszType )
{
   const char * szName = NULL;
   PHB_EXPR pVal;
   int i, nParams;

   if( s_fCurrentSpread || ! s_pCurrentFuncNode || ! s_szCurrentFunc[ 0 ] ||
       ! s_pRefTab )
      return 0;
   pVal = hb_refTabStmtDeclaredDefault( pStmt, &szName );
   if( ! pVal || ! szName )
      return 0;
   nParams = hb_refTabParamCount( s_pRefTab, s_szCurrentFunc );
   for( i = 0; i < nParams; i++ )
   {
      const HB_REFPARAM * pP = hb_refTabParam( s_pRefTab, s_szCurrentFunc, i );
      PHB_AST_NODE pDecl = NULL;
      if( ! pP || ! pP->szName || hb_stricmp( pP->szName, szName ) != 0 )
         continue;
      if( hb_csDeclaredParamDefault( s_pCurrentFuncNode, s_szCurrentFunc, i,
                                     pP->szName, &pDecl ) != pVal ||
          pDecl != pStmt )
         return 0;
      if( pszParam )
         *pszParam = pP->szName;
      if( ppVal )
         *ppVal = pVal;
      if( pszType )
         *pszType = hb_csSlotTypeName( s_szCurrentFunc, i, pP->szName );
      if( hb_refTabIsRef( s_pRefTab, s_szCurrentFunc, i ) )
         return hb_csIsCsConstExpr( pVal ) ? 1 : 0;
      if( hb_csIsCsConstExpr( pVal ) &&
          i > hb_csLastRefSlot( s_szCurrentFunc ) )
         return 1;
      return 2;
   }
   return 0;
}

/* True when szMember is a CLASS VAR (CLASSDATA — a static, class-level
   member) of class szClass. A `Self:` access to such a member must
   emit `Class.member`, not `this.member`: the field is emitted static
   and C# rejects an instance reference to it (CS0176). Only the
   directly-named class is searched — inherited class vars (rare) fall
   through to the plain `this.` emit. */
static HB_BOOL hb_csIsClassVar( const char * szClass, const char * szMember )
{
   PHB_AST_NODE pStmt;

   if( ! szClass || ! *szClass || ! szMember )
      return HB_FALSE;

   for( pStmt = s_pClassList; pStmt; pStmt = pStmt->pNext )
   {
      if( pStmt->type == HB_AST_CLASS &&
          pStmt->value.asClass.szName &&
          hb_stricmp( pStmt->value.asClass.szName, szClass ) == 0 )
      {
         PHB_AST_NODE pMember;
         for( pMember = pStmt->value.asClass.pMembers; pMember;
              pMember = pMember->pNext )
         {
            if( pMember->type == HB_AST_CLASSDATA &&
                pMember->value.asClassData.iKind == HB_AST_DATA_CLASS &&
                pMember->value.asClassData.szName &&
                hb_stricmp( pMember->value.asClassData.szName, szMember ) == 0 )
               return HB_TRUE;
         }
         return HB_FALSE;
      }
   }
   return HB_FALSE;
}

/* True when the CURRENT class declares szMember with a type mapping
   to C# int (source `as int`). Writes into such members need the
   (int) coercion, mirroring int-typed locals. */
static HB_BOOL hb_csMemberIsInteger( const char * szMember )
{
   PHB_AST_NODE pStmt;

   if( ! s_szCurrentClass[ 0 ] || ! szMember )
      return HB_FALSE;

   for( pStmt = s_pClassList; pStmt; pStmt = pStmt->pNext )
   {
      if( pStmt->type == HB_AST_CLASS &&
          pStmt->value.asClass.szName &&
          hb_stricmp( pStmt->value.asClass.szName, s_szCurrentClass ) == 0 )
      {
         PHB_AST_NODE pMember;
         for( pMember = pStmt->value.asClass.pMembers; pMember;
              pMember = pMember->pNext )
         {
            if( pMember->type == HB_AST_CLASSDATA &&
                pMember->value.asClassData.szName &&
                hb_stricmp( pMember->value.asClassData.szName,
                            szMember ) == 0 )
               /* declared `AS INTEGER` (or `as int`), or undeclared and
                  an `i` name, which the prefix makes long */
               return hb_stricmp( hb_csTypeMap(
                         pMember->value.asClassData.szType
                            ? pMember->value.asClassData.szType
                            : hb_astInferType( szMember, NULL ) ), "long" ) == 0;
         }
         break;   /* not this class's own: an ancestor's, if anyone's */
      }
   }
   /* An inherited member. Its declaration is an ancestor's, often in
      another file, so the reftab's Class::member rows carry its type
      (the scan's hb_refTabSetReturnType), read up the INHERIT chain as
      hb_csSendMemberIsInteger reads them for a typed receiver; a row
      without a type is an undeclared member, whose name decides, as for
      the class's own. Without this, TextTranLine's `::nType := nType`
      (nType declared AS INTEGER by TranLine) got no cast and was CS0266
      once the value was a decimal parameter (EasiPOS, plan C4,
      2026-10-16; test153). */
   if( s_pRefTab )
   {
      const char * szCls = s_szCurrentClass;
      int iDepth;
      for( iDepth = 0; szCls && iDepth < 16; iDepth++ )
      {
         const char * szKey = hb_refTabMethodKey( szCls, szMember );
         const char * szMT = hb_refTabReturnType( s_pRefTab, szKey );
         if( szMT )
            return hb_stricmp( szMT, "INTEGER" ) == 0;
         if( hb_refTabParamCount( s_pRefTab, szKey ) >= 0 )
            return hb_stricmp( hb_csTypeMap(
                      hb_astInferType( szMember, NULL ) ), "long" ) == 0;
         szCls = hb_refTabClassParent( s_pRefTab, szCls );
      }
   }
   return HB_FALSE;
}

/* True when szName is any declared member of class szClass — a DATA
   member of any kind (VAR / CLASS VAR / ACCESS / ASSIGN) or a METHOD —
   walking the parent chain so inherited members count as declared. A
   `Self:` access to a name not declared anywhere in the hierarchy is
   either a dynamic class's dictionary-backed member or a name Harbour
   resolves at runtime; the caller routes it through `((dynamic)this)`
   so the DLR handles it rather than a missing static field surfacing
   as CS1061. An ancestor declared in another file is asked through the
   reftab, whose member and method rows hb_csClassMethodKey() walks up
   that ancestor's own parents: without it a member inherited across
   files went through `((dynamic)this)` — TestSuite's oTestAssert 505
   times in ormtestsuite.cs, Dialog's SendDialogData() and oPOSStatus
   from every dialog subclass (test131). */
static HB_BOOL hb_csIsDeclaredMember( const char * szClass, const char * szName )
{
   int iGuard = 0;   /* bound the walk against accidental inherit cycles */

   if( ! szClass || ! *szClass || ! szName )
      return HB_FALSE;

   while( szClass && *szClass && iGuard++ < 64 )
   {
      PHB_AST_NODE pStmt;
      const char * szParent = NULL;
      HB_BOOL fFoundClass = HB_FALSE;

      for( pStmt = s_pClassList; pStmt; pStmt = pStmt->pNext )
      {
         if( pStmt->type == HB_AST_CLASS &&
             pStmt->value.asClass.szName &&
             hb_stricmp( pStmt->value.asClass.szName, szClass ) == 0 )
         {
            PHB_AST_NODE pMember;
            for( pMember = pStmt->value.asClass.pMembers; pMember;
                 pMember = pMember->pNext )
            {
               const char * szMember = NULL;
               if( pMember->type == HB_AST_CLASSDATA )
                  szMember = pMember->value.asClassData.szName;
               else if( pMember->type == HB_AST_CLASSMETHOD )
                  szMember = pMember->value.asClassMethod.szName;
               if( szMember && hb_stricmp( szMember, szName ) == 0 )
                  return HB_TRUE;
            }
            szParent    = pStmt->value.asClass.szParent;
            fFoundClass = HB_TRUE;
            break;
         }
      }

      if( ! fFoundClass )
      {
         /* a class of another file: its rows, and its ancestors' */
         char szKey[ 256 ];
         return s_pRefTab &&
                hb_csClassMethodKey( szClass, szName, szKey, sizeof( szKey ) ) != NULL;
      }
      szClass = szParent;   /* ascend to the parent and repeat */
   }
   return HB_FALSE;
}

/* Is szClass, or an ancestor, a dynamic class - one whose methods send
   ::&(name), so an instance may hold members no declaration names
   (SQLtTable's bag: an ad-hoc table's fields)? A send on such a receiver
   to a member nothing declares goes through `((dynamic)recv)`. */
static HB_BOOL hb_csClassIsDynamic( const char * szClass )
{
   int iDepth;

   if( ! s_pRefTab )
      return HB_FALSE;
   for( iDepth = 0; szClass && *szClass && iDepth < 16; iDepth++ )
   {
      if( hb_refTabIsClassDynamic( s_pRefTab, szClass ) )
         return HB_TRUE;
      szClass = hb_refTabClassParent( s_pRefTab, szClass );
   }
   return HB_FALSE;
}

/* Inside a method, does the class being emitted - or an ancestor, here or
   in another file (the reftab's method and member rows) - have a member
   called szName? Harbour's `name( ... )` is always the function; C#'s
   unqualified call binds to the member first, so dialog.prg's
   `method EnableScanners()`, which calls scanio.prg's procedure of the
   same name, called itself until the stack overflowed. */
static HB_BOOL hb_csMemberShadowsFunc( const char * szName )
{
   const char * szCls;
   int iDepth;

   if( ! s_szCurrentClass[ 0 ] || ! szName )
      return HB_FALSE;
   if( hb_csIsDeclaredMember( s_szCurrentClass, szName ) )
      return HB_TRUE;
   if( ! s_pRefTab )
      return HB_FALSE;
   for( szCls = s_szCurrentClass, iDepth = 0; szCls && *szCls && iDepth < 16;
        iDepth++ )
   {
      char szKey[ 256 ];
      hb_snprintf( szKey, sizeof( szKey ), "%s::%s__%s", szCls, szCls, szName );
      if( hb_refTabParamCount( s_pRefTab, szKey ) >= 0 )
         return HB_TRUE;
      hb_snprintf( szKey, sizeof( szKey ), "%s::%s", szCls, szName );
      if( hb_refTabParamCount( s_pRefTab, szKey ) >= 0 )
         return HB_TRUE;
      szCls = hb_refTabClassParent( s_pRefTab, szCls );
   }
   return HB_FALSE;
}

/* True when a parameter, local or codeblock parameter in scope is spelt
   exactly szName, as the emitter writes each in its declared spelling:
   C# compares names with their case, so a loop's `i` does not hide
   HbRuntime's `I`. */
static HB_BOOL hb_csLocalSpelt( const char * szName )
{
   const char * szParam = hb_csResolveLocal( szName );
   int i;

   if( szParam && strcmp( szParam, szName ) == 0 )
      return HB_TRUE;
   for( i = 0; i < s_iLocalCount; i++ )
      if( s_pLocalNames[ i ] && strcmp( s_pLocalNames[ i ], szName ) == 0 )
         return HB_TRUE;
   for( i = ( s_iCbScope < HB_CS_MAXCBSCOPE ? s_iCbScope : HB_CS_MAXCBSCOPE ) - 1; i >= 0; i-- )
   {
      PHB_CBVAR pVar;
      for( pVar = s_apCbScope[ i ]; pVar; pVar = pVar->pNext )
         if( pVar->szName && strcmp( pVar->szName, szName ) == 0 )
            return HB_TRUE;
   }
   return HB_FALSE;
}

/* An HbRuntime method as a call names it: bare, as C# a person writes
   would, since the program's project imports HbRuntime statically. It
   keeps `HbRuntime.` where C# would bind the bare name to something
   nearer: a parameter, local or codeblock parameter spelt the same, a
   member of the class being emitted or of an ancestor (Queue's and
   Stack's `Len`, SQLtTable's `Eval`), or a program function the reftab
   has (Program is imported statically beside HbRuntime, and C# would
   choose between the two). */
static const char * hb_csRuntime( const char * szName )
{
   static char s_szBuf[ 4 ][ 160 ];
   static int  s_iBuf = 0;

   if( szName &&
       ( hb_csLocalSpelt( szName ) ||
         hb_csMemberShadowsFunc( szName ) ||
         ( s_pRefTab && hb_refTabParamCount( s_pRefTab, szName ) >= 0 ) ) )
   {
      char * szBuf = s_szBuf[ s_iBuf++ & 3 ];
      hb_snprintf( szBuf, sizeof( s_szBuf[ 0 ] ), "HbRuntime.%s", szName );
      return szBuf;
   }
   return szName;
}

/* The built-in OO helper Super is emitted as an extension method on
   `object` (HbObjectExtensions). The DLR does not resolve extension
   methods, so a `Self:` call to it must stay `this.` (compile-time
   bound); routing it through `((dynamic)this)` would throw
   RuntimeBinderException at runtime. It is never a declared member, so
   the undeclared-member check would otherwise divert it. (className,
   the other built-in, goes to HbRuntime.CLASSNAME before any of this.) */
static HB_BOOL hb_csIsBuiltinObjMsg( const char * szMsg )
{
   return ( HB_BOOL ) ( szMsg && hb_stricmp( szMsg, "Super" ) == 0 );
}

/* ---- ref-shim for USUAL-ref parameters ----

   C# `ref` is invariant: a `ref decimal` argument cannot bind to a
   `ref dynamic` parameter. Harbour's polymorphic by-ref params (an
   x-prefixed slot marked by-ref) emit as `ref dynamic`, yet callers
   routinely pass a typed lvalue by reference: LoadStaticField(row,
   @oStatus:nConsec), POSBrowse(..., @nSelection). The fix is a
   per-call shim: copy the typed lvalue into a `dynamic` temp, pass
   the temp by ref, copy it back. Only viable in statement context,
   where the temp and copies can live in a brace block (see the
   HB_AST_EXPRSTMT handler). */

#define HB_CS_MAXSHIM 64

/* When non-NULL during a funcall emit, s_aRefShim[iPos] != 0 means
   argument iPos must be emitted as `ref _hbref<base>_<iPos>` — the temp
   was already declared by the enclosing brace block, named with the
   base id in s_iRefShimBase. Consumed (and cleared) by hb_csEmitCallArgs
   so nested calls don't inherit it. */
static const HB_BOOL * s_aRefShim     = NULL;
static int             s_iRefShimBase = 0;   /* name base of the call being emitted */
static HB_BOOL         s_fBaseCallArgs = HB_FALSE;  /* emitting the args of a `base.M(...)` call */
/* Shim-block nesting depth, used as the `_hbref<base>` / `_hbcall<base>`
   id: incremented on entering a shim/hoist block and decremented on
   leaving, so a nested block gets a higher base than its enclosing one
   (no CS0136) while sequential sibling blocks reuse the same low number.
   Returns to 0 between top-level statements; reset per function for
   safety. */
static int             s_iShimDepth   = 0;

/* BEGIN SEQUENCE nesting depth: the suffix of the catch variable
   (`__hb_brk<n>` / `__hb_ex<n>`), so a sequence inside a RECOVER does
   not redeclare its enclosing catch's variable (CS0136). */
static int             s_iSeqDepth    = 0;

/* Hoisting: a funcall lifted out of a condition / return expression into
   a preceding statement. While s_pHoistCall is non-NULL, hb_csEmitExpr
   emits s_szHoistVar in place of that exact funcall node, so the original
   expression reads the already-computed result. */
static PHB_EXPR s_pHoistCall = NULL;
static char     s_szHoistVar[ 96 ] = "";
/* FOR EACH loops whose body reads an enumerator message
   (`x:__enumKey()`): the loop runs over HbRuntime.HbEnumPairs, the
   variable is bound to the pair's Value, and the messages read the
   pair (`__hb_kv_<var>.Key`). Innermost last. */
#define HB_CS_MAX_ENUMPAIR 16
static const char * s_aEnumPairVar[ HB_CS_MAX_ENUMPAIR ];
static int          s_iEnumPairDepth = 0;

/* Look up parameter iPos of a called function in the reftab. A
   file-scoped STATIC function is keyed <FileBase>::<Name> there (the
   scan pass registers it that way), but a call site only carries the
   bare name — a plain hb_refTabParam(szFunc) misses, and the caller
   then loses the parameter types / names. Reftab lookups are
   case-insensitive, so s_szFileBase's casing doesn't matter. */
static const HB_REFPARAM * hb_csCallParam( const char * szFunc, int iPos )
{
   if( ! szFunc || ! s_pRefTab )
      return NULL;
   if( hb_csIsFileStaticFunc( szFunc ) && s_szFileBase[ 0 ] )
   {
      char szKey[ 256 ];
      const HB_REFPARAM * pP;
      hb_snprintf( szKey, sizeof( szKey ), "%s::%s", s_szFileBase, szFunc );
      pP = hb_refTabParam( s_pRefTab, szKey, iPos );
      if( pP )
         return pP;
   }
   return hb_refTabParam( s_pRefTab, szFunc, iPos );
}

/* True when parameter iPos of szFunc is a by-ref ARRAY slot the callee
   never reassigns. A List<dynamic> is a reference type, so element and
   length changes propagate without `ref`; the `ref` is only needed when
   the variable is repointed (`p := ...`). Such a slot is emitted as a
   plain `List<dynamic>` parameter, and call sites pass it without `ref`
   and without a shim. */
static HB_BOOL hb_csParamElidesArrayRef( const char * szFunc, int iPos )
{
   const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
   return pP && pP->fByRef && ! pP->fReassigned &&
          hb_astIsArrayType( pP->szType );   /* ARRAY, or ARRAY<T> declared */
}

/* Whether parameter iPos of szFunc is actually emitted as `ref` — the
   reftab by-ref flag minus the array slots elided to a plain List<dynamic>.
   The short-overload generator keys off this so it doesn't manufacture a
   `ref _argN` against a parameter that emits plain. */
static HB_BOOL hb_csParamEmitsRef( const char * szFunc, int iPos )
{
   return s_pRefTab && hb_refTabIsRef( s_pRefTab, szFunc, iPos ) &&
          ! hb_csParamElidesArrayRef( szFunc, iPos );
}

/* Where a routine's short overload begins: the index of its first
   parameter emitted `ref`, when it gets a short overload at all, else
   -1. It gets one when the reftab recorded a call that stops before
   that slot (the arity bitmap the scan keeps, bit n for n arguments)
   and the routine is not called with a spread. One answer for the
   declaration (hb_csEmitFunc) and for every call (hb_csEmitCallArgs),
   so a call that stops before the slot binds the method the
   declaration emits, where it used to be padded up to the last ref
   with `ref HbDiscard<T>.Value` and bind the canonical: only a call
   with no argument at all reached a short overload (EasiPOS: 64 calls,
   368 padded, 138 of 147 short overloads bound by nothing). An empty
   bitmap means no such call: the pipeline and the suite scan before
   they emit, so it no longer stands for "never scanned, emit anyway".
   szRow is the routine's reftab key (`<FileBase>::<Name>` for a
   file-static). */
static int hb_csShortOverloadFirstRef( const char * szRow )
{
   int iCount, k, iFirstRef = -1;
   HB_U64 bitArities, shortMask;

   if( ! szRow || ! *szRow || ! s_pRefTab ||
       hb_refTabIsCalledVarargs( s_pRefTab, szRow ) )
      return -1;
   iCount = hb_refTabParamCount( s_pRefTab, szRow );
   for( k = 0; k < iCount; k++ )
      if( hb_csParamEmitsRef( szRow, k ) )
      {
         iFirstRef = k;
         break;
      }
   if( iFirstRef < 0 )
      return -1;
   /* Every arity from 0 through iFirstRef is a call the short overload
      serves: its parameters are the slots before the ref, each
      defaulted. */
   bitArities = hb_refTabCallArities( s_pRefTab, szRow );
   shortMask = ( ( ( HB_U64 ) 1 ) << ( iFirstRef + 1 ) ) - 1;
   return ( bitArities & shortMask ) != 0 ? iFirstRef : -1;
}

/* Warn when a call passes an array by-ref (`@aArr`) to a parameter the
   callee never reassigns: the `@` is redundant (a List<dynamic> is a
   reference type, so element mutation already propagates), and the slot
   is emitted as a plain `List<dynamic>`. One warning per call site. */
static void hb_csWarnArrayRefElided( const char * szFunc, PHB_EXPR pParms )
{
   PHB_EXPR pHead, pItem;
   int iPos = 0, iFirst = -1;

   if( ! szFunc || ! s_pRefTab || ! pParms )
      return;
   if( pParms->ExprType == HB_ET_LIST ||
       pParms->ExprType == HB_ET_ARGLIST ||
       pParms->ExprType == HB_ET_MACROARGLIST )
      pHead = pParms->value.asList.pExprList;
   else
      pHead = pParms;

   for( pItem = pHead; pItem; pItem = pItem->pNext, iPos++ )
   {
      if( pItem->ExprType != HB_ET_VARREF &&
          pItem->ExprType != HB_ET_REFERENCE )
         continue;
      if( iFirst < 0 && hb_csParamElidesArrayRef( szFunc, iPos ) )
         iFirst = iPos;
   }

   if( iFirst >= 0 && s_pCompCtx )
      fprintf( stderr,
               "hbtranspiler: %s(%d): warning W0023  "
               "'@' on array parameter #%d of '%s' is redundant — "
               "the callee never reassigns it\n",
               s_pCompCtx->currModule
                  ? hb_strCollapsePath( s_pCompCtx->currModule ) : "?",
               s_iCurrentStmtLine, iFirst + 1, szFunc );
}

/* The reftab key for a function being emitted. A file-scoped STATIC
   is keyed <FileBase>::<Name>; emitting it under the bare name would
   read a same-named global function's entry instead — wrong param
   types, ref flags and arity. szBuf must hold the composed key. */
static const char * hb_csFuncRefKey( const char * szName,
                                     char * szBuf, HB_SIZE nBuf )
{
   if( szName && hb_csIsFileStaticFunc( szName ) && s_szFileBase[ 0 ] )
   {
      hb_snprintf( szBuf, nBuf, "%s::%s", s_szFileBase, szName );
      return szBuf;
   }
   return szName;
}

/* Fill pfShim[0..iMax) for each @arg slot of pCall that needs a ref-shim,
   returning the count. C# `ref` is invariant, so a `ref dynamic` argument
   can't bind a typed `ref` parameter (or vice versa), and a property /
   dynamic member / array element isn't a ref-able storage location at all.
   Both are fixed by copying the lvalue into a temp typed as the parameter,
   passing the temp, and copying it back.

   A field/element (HB_ET_REFERENCE) always needs the temp. A plain @var
   (HB_ET_VARREF) binds the parameter directly when its inferred type
   already matches, so it is shimmed only on a real mismatch — shimming a
   matching @var would needlessly wrap (and, inside a condition, hoist) a
   call that compiles fine. */
/* `::Super:Method(...)` — an outer SEND whose receiver is `Self:Super`. */
static HB_BOOL hb_csIsSuperSend( PHB_EXPR pExpr )
{
   PHB_EXPR pObj = pExpr->value.asMessage.pObject;
   return pObj && pObj->ExprType == HB_ET_SEND &&
          pObj->value.asMessage.pObject &&
          pObj->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
          pObj->value.asMessage.pObject->value.asSymbol.name &&
          hb_stricmp( pObj->value.asMessage.pObject->value.asSymbol.name, "Self" ) == 0 &&
          pObj->value.asMessage.szMessage &&
          hb_stricmp( pObj->value.asMessage.szMessage, "Super" ) == 0;
}

/* The reftab key a SEND's arguments should match: the defining class's
   row for a resolvable receiver or for Super, else "" — dynamic
   dispatch, where C# allows no `ref` and so no shim. */
static const char * hb_csSendCallKey( PHB_EXPR pExpr, char * szBuf, HB_SIZE nBuf )
{
   const char * szKey = NULL;

   if( hb_csIsSuperSend( pExpr ) )
   {
      const char * szParent = ( s_pRefTab && s_szCurrentClass[ 0 ] )
         ? hb_refTabClassParent( s_pRefTab, s_szCurrentClass ) : NULL;
      if( szParent )
         szKey = hb_csMethodKeyInChain( szParent, pExpr->value.asMessage.szMessage,
                                        szBuf, nBuf );
   }
   else
      szKey = hb_csSendRefKey( pExpr->value.asMessage.pObject,
                               pExpr->value.asMessage.szMessage, szBuf, nBuf );
   if( ! szKey )
   {
      szBuf[ 0 ] = '\0';
      szKey = szBuf;
   }
   return szKey;
}

/* Does pExpr call a routine with no value, a PROCEDURE or a method declared
   as one (C# void)? A codeblock whose last expression is such a call yields
   NIL in Harbour; in C# it is a statement lambda returning null. As an
   expression lambda it would compile only while the call binds at run time
   (an argument dynamic), and then fail, void having no value. */
static HB_BOOL hb_csIsProcedureCall( PHB_EXPR pExpr )
{
   char szBuf[ 256 ];
   while( pExpr && pExpr->ExprType == HB_ET_LIST &&
          pExpr->value.asList.pExprList &&
          ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   if( ! pExpr || ! s_pRefTab )
      return HB_FALSE;
   if( pExpr->ExprType == HB_ET_FUNCALL )
   {
      PHB_EXPR pName = pExpr->value.asFunCall.pFunName;
      if( ! pName || pName->ExprType != HB_ET_FUNNAME || ! pName->value.asSymbol.name )
         return HB_FALSE;
      return hb_refTabIsProcedure( s_pRefTab,
         hb_csFuncRefKey( pName->value.asSymbol.name, szBuf, sizeof( szBuf ) ) );
   }
   if( pExpr->ExprType == HB_ET_SEND && pExpr->value.asMessage.szMessage )
   {
      const char * szKey = hb_csSendCallKey( pExpr, szBuf, sizeof( szBuf ) );
      return szKey && szKey[ 0 ] && hb_refTabIsProcedure( s_pRefTab, szKey );
   }
   return HB_FALSE;
}

/* A call site whose by-ref slots may need shims — a FUNCALL, or a SEND
   with a resolvable callee — as (reftab key, argument-list head). */
static HB_BOOL hb_csCallView( PHB_EXPR pCall, const char ** pszFunc,
                              PHB_EXPR * ppHead, char * szKeyBuf, HB_SIZE nBuf )
{
   if( ! pCall )
      return HB_FALSE;
   if( pCall->ExprType == HB_ET_FUNCALL )
   {
      if( ! pCall->value.asFunCall.pFunName ||
          pCall->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME ||
          ! pCall->value.asFunCall.pFunName->value.asSymbol.name )
         return HB_FALSE;
      *pszFunc = pCall->value.asFunCall.pFunName->value.asSymbol.name;
      *ppHead  = hb_csFunCallArgHead( pCall );
      return HB_TRUE;
   }
   if( pCall->ExprType == HB_ET_SEND && pCall->value.asMessage.szMessage &&
       pCall->value.asMessage.pParms )
   {
      PHB_EXPR pParms = pCall->value.asMessage.pParms;
      const char * szKey = hb_csSendCallKey( pCall, szKeyBuf, nBuf );
      if( ! szKey[ 0 ] )
         return HB_FALSE;
      if( pParms->ExprType == HB_ET_LIST || pParms->ExprType == HB_ET_ARGLIST ||
          pParms->ExprType == HB_ET_MACROARGLIST )
         pParms = pParms->value.asList.pExprList;
      *pszFunc = szKey;
      *ppHead  = pParms;
      return HB_TRUE;
   }
   return HB_FALSE;
}

static int hb_csCollectRefShims( PHB_EXPR pCall, HB_BOOL * pfShim, int iMax )
{
   const char * szFunc = NULL;
   PHB_EXPR pHead = NULL, pItem;
   char szKey[ 256 ];
   int iPos, iCount = 0;

   for( iPos = 0; iPos < iMax; iPos++ )
      pfShim[ iPos ] = HB_FALSE;

   if( ! pCall || ! s_pRefTab ||
       ! hb_csCallView( pCall, &szFunc, &pHead, szKey, sizeof( szKey ) ) )
      return 0;

   for( pItem = pHead, iPos = 0; pItem && iPos < iMax;
        pItem = pItem->pNext, iPos++ )
   {
      const HB_REFPARAM * pP;
      if( pItem->ExprType == HB_ET_NONE )
         continue;   /* omitted slot — padded by hb_csEmitCallArgs */
      pP = hb_csCallParam( szFunc, iPos );
      if( ! pP || ! pP->fByRef )
         continue;
      /* By-ref array slot the callee never reassigns: emitted as a plain
         `List<dynamic>` param, so no `ref` and no shim — element mutation
         flows through the shared reference. */
      if( hb_csParamElidesArrayRef( szFunc, iPos ) )
         continue;
      /* A plain variable (HB_ET_VARIABLE or HB_ET_VARREF) binds via
         `ref var` directly when its type already equals the parameter's,
         so no shim — otherwise we'd wrap (and hoist) calls that compile
         fine. Everything else — field access, array element, literal,
         expression — is not a ref-able C# storage location and needs a
         temp. hb_csEmitShimWriteback then copies back only for the @
         shapes (HB_ET_VARREF / HB_ET_REFERENCE); a non-@ arg means the
         author wanted value semantics (Harbour treats the parameter as
         a local copy at the call site), so we skip the writeback. */
      if( pItem->ExprType == HB_ET_VARREF ||
          pItem->ExprType == HB_ET_VARIABLE )
      {
         const char * szArgName = pItem->value.asSymbol.name;
         char szBuf[ 96 ];
         const char * szParamCs = hb_csShimSlotType( pP, szBuf, sizeof( szBuf ) );
         const char * szArgCs =
            hb_csTypeMap( hb_csArgVarType( szArgName ) );
         if( strcmp( szParamCs, szArgCs ) == 0 )
            continue;   /* `ref var` binds the parameter directly */
      }
      pfShim[ iPos ] = HB_TRUE;
      iCount++;
   }
   return iCount;
}

/* Emit the lvalue under an @arg item — HB_ET_VARREF wraps a plain
   variable, HB_ET_REFERENCE a field access or array element. For non-@
   arg shapes (HB_ET_VARIABLE, HB_ET_SEND, HB_ET_ARRAYAT, literal /
   expression) just emit the expression directly: the shim temp's
   initializer reads from it, and (for the writeback path) the same
   expression on the LHS is a writable lvalue for VARIABLE / SEND /
   ARRAYAT shapes. hb_csEmitShimWriteback guards against writing to
   literals or other non-lvalues. */
static void hb_csEmitRefTarget( PHB_EXPR pItem, FILE * yyc )
{
   if( pItem->ExprType == HB_ET_REFERENCE )
      hb_csEmitExpr( pItem->value.asReference, yyc, HB_FALSE );
   else  /* HB_ET_VARREF, or any non-@ shim shape */
      hb_csEmitExpr( pItem, yyc, HB_FALSE );
}

/* True if a non-@ shimmed arg has a writable lvalue we should copy the
   shim temp back into. Variables and class DATA / member accesses qualify;
   literals and arbitrary expressions don't. (@ shapes always writeback
   in the existing path — that's the whole point of `@`.) */
static HB_BOOL hb_csShimWritesBack( PHB_EXPR pItem )
{
   if( ! pItem )
      return HB_FALSE;
   switch( pItem->ExprType )
   {
      /* @-marked shapes: caller explicitly asked for ref → writeback. */
      case HB_ET_VARREF:
      case HB_ET_REFERENCE:
         return HB_TRUE;
      /* Non-@ shapes: caller wanted value semantics. Skip writeback. */
      default:
         return HB_FALSE;
   }
}

/* The C# type a shim temp must take to bind parameter pP by ref: exactly
   the parameter's emitted type, so `ref temp` is invariant-compatible.
   USUAL / untyped → dynamic. A nilable typed slot keeps its `?`. */
static const char * hb_csShimSlotType( const HB_REFPARAM * pP, char * szBuf,
                                       HB_SIZE nBuf )
{
   const char * szSlot = NULL;
   const char * szCs;
   if( pP && pP->szNetType )
      return pP->szNetType;   /* a .NET method's int / uint */
   if( pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
      szSlot = pP->szType;
   szCs = hb_csTypeMap( szSlot );
   if( pP && pP->fNilable && strcmp( szCs, "dynamic" ) != 0 )
   {
      hb_snprintf( szBuf, nBuf, "%s?", szCs );
      return szBuf;
   }
   return szCs;
}

/* Name the shim temp that backs a by-ref @arg. A plain @var becomes
   `_hbref_<var>` (the variable name reads cleanly and is unique within a
   call); a field / array element becomes `_hbref_<leaf>_<pos>` (the leaf
   identifier can repeat, so the arg position keeps it unique). A nested
   shim block (iDepth > 0) prefixes the depth so it can't shadow an
   enclosing block's temp (CS0136). Deterministic in (pItem, iDepth, iPos)
   so the temp declaration, the `ref` argument and the write-back all
   compute the same name without shared state. szBuf must hold it. */
static const char * hb_csShimTempName( PHB_EXPR pItem, int iDepth, int iPos,
                                       char * szBuf, HB_SIZE nBuf )
{
   const char * szLeaf = NULL;
   HB_BOOL fRef = HB_FALSE;
   char szPfx[ 16 ];

   if( pItem->ExprType == HB_ET_VARREF )
      szLeaf = pItem->value.asSymbol.name;
   else if( pItem->ExprType == HB_ET_VARIABLE )
   {
      /* Non-@ shim: caller passed the var without @ but the param is by-ref
         and the types disagree, so we shim the value. Position-disambiguate
         to avoid colliding with a sibling @var at a different slot. */
      szLeaf = pItem->value.asSymbol.name;
      fRef = HB_TRUE;
   }
   else if( pItem->ExprType == HB_ET_REFERENCE )
   {
      PHB_EXPR pInner = pItem->value.asReference;
      fRef = HB_TRUE;
      if( pInner )
      {
         if( pInner->ExprType == HB_ET_SEND &&
             pInner->value.asMessage.szMessage )
            szLeaf = pInner->value.asMessage.szMessage;       /* obj:member */
         else if( pInner->ExprType == HB_ET_VARIABLE )
            szLeaf = pInner->value.asSymbol.name;
         else if( pInner->ExprType == HB_ET_ARRAYAT &&
                  pInner->value.asList.pExprList &&
                  pInner->value.asList.pExprList->ExprType == HB_ET_VARIABLE )
            szLeaf = pInner->value.asList.pExprList->value.asSymbol.name; /* arr[i] */
      }
   }
   else if( pItem->ExprType == HB_ET_SEND &&
            pItem->value.asMessage.szMessage )
      szLeaf = pItem->value.asMessage.szMessage, fRef = HB_TRUE;
   else if( pItem->ExprType == HB_ET_ARRAYAT &&
            pItem->value.asList.pExprList &&
            pItem->value.asList.pExprList->ExprType == HB_ET_VARIABLE )
      szLeaf = pItem->value.asList.pExprList->value.asSymbol.name, fRef = HB_TRUE;
   if( ! szLeaf || ! szLeaf[ 0 ] )
   {
      szLeaf = "arg";
      fRef   = HB_TRUE;   /* anonymous: force the pos suffix */
   }

   if( iDepth > 0 )
      hb_snprintf( szPfx, sizeof( szPfx ), "_hbref%d_", iDepth );
   else
      hb_strncpy( szPfx, "_hbref_", sizeof( szPfx ) - 1 );

   if( fRef )
      hb_snprintf( szBuf, nBuf, "%s%s_%d", szPfx, szLeaf, iPos );
   else
      hb_snprintf( szBuf, nBuf, "%s%s", szPfx, szLeaf );
   return szBuf;
}

/* Declare a `<paramtype> <shimname> = <lvalue>;` temp for each shimmed
   arg (see hb_csShimTempName for the naming, which encodes the nesting
   depth iBase so a nested block can't shadow an enclosing one). */
static void hb_csEmitShimTemps( const char * szFunc, PHB_EXPR pHead,
                                const HB_BOOL * aShim, int iBase,
                                FILE * yyc, int iIndent )
{
   PHB_EXPR pArg;
   int iArg;
   for( pArg = pHead, iArg = 0; pArg; pArg = pArg->pNext, iArg++ )
   {
      if( iArg < HB_CS_MAXSHIM && aShim[ iArg ] )
      {
         char szType[ 96 ], szName[ 96 ];
         const HB_REFPARAM * pP = hb_csCallParam( szFunc, iArg );
         const char * szSlot = hb_csShimSlotType( pP, szType, sizeof( szType ) );
         PHB_EXPR pTarget = pArg->ExprType == HB_ET_REFERENCE
            ? pArg->value.asReference : pArg;
         /* A long slot (an `i` parameter) seeded from a Harbour number:
            the same coercion the write-back gives the other direction */
         HB_BOOL fIntCast = strncmp( szSlot, "long", 4 ) == 0 &&   /* long, long? */
                            ! hb_csExprIsCsIntegral( pTarget );
         hb_csEmitIndent( yyc, iIndent );
         if( pP && pP->szNetType )
         {
            /* A .NET method's int / uint: its out reads nothing, so the
               temporary is only declared; its ref takes the value
               narrowed, an overflow thrown rather than wrapped. */
            hb_csShimTempName( pArg, iBase, iArg, szName, sizeof( szName ) );
            if( pP->fOut )
               fprintf( yyc, "%s %s;\n", szSlot, szName );
            else
            {
               fprintf( yyc, "%s %s = checked((%s)(", szSlot, szName, szSlot );
               hb_csEmitRefTarget( pArg, yyc );
               fprintf( yyc, "));\n" );
            }
            continue;
         }
         fprintf( yyc, "%s %s = %s", szSlot,
                  hb_csShimTempName( pArg, iBase, iArg, szName, sizeof( szName ) ),
                  fIntCast ? "(long)(" : "" );
         hb_csEmitRefTarget( pArg, yyc );
         fprintf( yyc, "%s;\n", fIntCast ? ")" : "" );
      }
   }
}

/* Copy each shim temp back into its lvalue after the call. The @ shapes
   (HB_ET_VARREF / HB_ET_REFERENCE) always writeback; non-@ shapes
   (HB_ET_VARIABLE, HB_ET_SEND, HB_ET_ARRAYAT, literal, expression) get
   value semantics — the caller didn't mark the slot @, so they treated
   the parameter as a local copy in Harbour and the writeback would mutate
   state the author expected to stay put. hb_csShimWritesBack draws the
   line. */
static void hb_csEmitShimWriteback( PHB_EXPR pHead, const HB_BOOL * aShim,
                                    int iBase, FILE * yyc, int iIndent )
{
   PHB_EXPR pArg;
   int iArg;
   for( pArg = pHead, iArg = 0; pArg; pArg = pArg->pNext, iArg++ )
   {
      if( iArg < HB_CS_MAXSHIM && aShim[ iArg ] &&
          hb_csShimWritesBack( pArg ) )
      {
         char szName[ 96 ];
         PHB_EXPR pTarget = pArg->ExprType == HB_ET_REFERENCE
            ? pArg->value.asReference : pArg;
         hb_csEmitIndent( yyc, iIndent );
         hb_csEmitRefTarget( pArg, yyc );
         /* An AS INTEGER member (C# long) fed from a decimal slot takes
            the same coercion an ordinary assignment into it gets. */
         if( pTarget && hb_csExprIsCsIntegral( pTarget ) )
            fprintf( yyc, " = (long)(%s);\n",
                     hb_csShimTempName( pArg, iBase, iArg, szName, sizeof( szName ) ) );
         else
            fprintf( yyc, " = %s;\n",
                     hb_csShimTempName( pArg, iBase, iArg, szName, sizeof( szName ) ) );
      }
   }
}

/* The arg list head of a funcall, unwrapped from its LIST node. */
static PHB_EXPR hb_csFunCallArgHead( PHB_EXPR pCall )
{
   PHB_EXPR pHead = pCall->value.asFunCall.pParms;
   if( pHead && ( pHead->ExprType == HB_ET_LIST ||
                  pHead->ExprType == HB_ET_ARGLIST ||
                  pHead->ExprType == HB_ET_MACROARGLIST ) )
      pHead = pHead->value.asList.pExprList;
   return pHead;
}

/* Find the first funcall within pExpr whose by-ref args need a shim. Used
   to hoist a ref-passing call out of a condition / return expression,
   where the brace-block shim can't be emitted in place. Descends through
   operators, iif and argument lists; depth-limited. */
static PHB_EXPR hb_csFindShimCall( PHB_EXPR pExpr, int iDepth )
{
   if( ! pExpr || iDepth > 32 )
      return NULL;
   if( pExpr->ExprType == HB_ET_FUNCALL || pExpr->ExprType == HB_ET_SEND )
   {
      HB_BOOL aShim[ HB_CS_MAXSHIM ];
      if( hb_csCollectRefShims( pExpr, aShim, HB_CS_MAXSHIM ) > 0 )
         return pExpr;
      if( pExpr->ExprType == HB_ET_FUNCALL )
         return hb_csFindShimCall( hb_csFunCallArgHead( pExpr ), iDepth + 1 );
      {
         PHB_EXPR pHit =
            hb_csFindShimCall( pExpr->value.asMessage.pObject, iDepth + 1 );
         if( pHit )
            return pHit;
         return hb_csFindShimCall( pExpr->value.asMessage.pParms, iDepth + 1 );
      }
   }
   switch( pExpr->ExprType )
   {
      case HB_ET_LIST: case HB_ET_ARGLIST: case HB_ET_MACROARGLIST:
      case HB_ET_IIF:
      {
         PHB_EXPR p = pExpr->value.asList.pExprList;
         while( p )
         {
            PHB_EXPR pHit = hb_csFindShimCall( p, iDepth + 1 );
            if( pHit )
               return pHit;
            p = p->pNext;
         }
         break;
      }
      default:
         if( pExpr->ExprType >= HB_EO_ASSIGN && pExpr->ExprType <= HB_EO_PREDEC )
         {
            PHB_EXPR pHit =
               hb_csFindShimCall( pExpr->value.asOperator.pLeft, iDepth + 1 );
            if( pHit )
               return pHit;
            return hb_csFindShimCall( pExpr->value.asOperator.pRight,
                                      iDepth + 1 );
         }
         break;
   }
   return NULL;
}

/* Hoist pCall: emit its shim temps, `var _hbcall<base> = <call>;` and the
   write-backs at iIndent, then arm s_pHoistCall so the surrounding
   expression substitutes that temp for the call. The caller has already
   opened the enclosing brace; it must clear s_pHoistCall once it has
   emitted that expression, close the brace, and call hb_csEndShimBlock()
   to pop the depth this pushed (the brace — and the if/return body in it
   — stays at this depth so nested shims get a higher base). */
static void hb_csBeginHoist( PHB_EXPR pCall, FILE * yyc, int iIndent )
{
   HB_BOOL aShim[ HB_CS_MAXSHIM ];
   const char * szFunc = NULL;
   PHB_EXPR pHead = NULL;
   char szKey[ 256 ];
   int iBase = s_iShimDepth++;

   hb_csCallView( pCall, &szFunc, &pHead, szKey, sizeof( szKey ) );

   hb_csCollectRefShims( pCall, aShim, HB_CS_MAXSHIM );
   hb_csEmitShimTemps( szFunc, pHead, aShim, iBase, yyc, iIndent );

   hb_csEmitIndent( yyc, iIndent );
   if( iBase > 0 )
      hb_snprintf( s_szHoistVar, sizeof( s_szHoistVar ), "_hbcall%d_%s",
                   iBase, szFunc );
   else
      hb_snprintf( s_szHoistVar, sizeof( s_szHoistVar ), "_hbcall_%s", szFunc );
   {
      /* A method's key is `Class::Class__Method`, and a file-static
         function's `file::func`: the temporary must be an identifier
         (`var _hbcall_EasiTSE::EasiTSE__FinishTender` was CS1001 the
         first time a method send with a shim stood in an expression,
         EasiPOS's fmde.prg; test154). */
      char * p;
      for( p = s_szHoistVar; *p; p++ )
         if( ! ( ( *p >= 'A' && *p <= 'Z' ) || ( *p >= 'a' && *p <= 'z' ) ||
                 ( *p >= '0' && *p <= '9' ) || *p == '_' ) )
            *p = '_';
   }
   fprintf( yyc, "var %s = ", s_szHoistVar );
   s_aRefShim   = aShim;
   s_iRefShimBase = iBase;
   s_pHoistCall = NULL;   /* emit the call itself, not the placeholder */
   hb_csEmitExpr( pCall, yyc, HB_FALSE );
   fprintf( yyc, ";\n" );
   hb_csEmitShimWriteback( pHead, aShim, iBase, yyc, iIndent );
   s_pHoistCall = pCall;  /* substitute in the surrounding expression */
}

/* Pop the depth pushed by hb_csBeginHoist or an inline shim block. */
static void hb_csEndShimBlock( void )
{
   if( s_iShimDepth > 0 )
      s_iShimDepth--;
}

/* Emit the argument list of a function or method call.

   pParms is typically an HB_ET_LIST/HB_ET_ARGLIST whose pExprList holds
   the args. Three jobs:

   1. HB_ET_VARREF items get prefixed with `ref ` to match the
      ref-marked parameter declaration.

   2. Trailing HB_ET_NONE slots (Harbour's empty-arg sentinel) are
      dropped entirely — the C# default values on the target function
      fill them in.

   3. Middle HB_ET_NONE slots — the Fred(x, , z) case — force a
      switch to C# named-argument syntax from that point onwards, so
      we emit Fred(x, c: z). We look up parameter names from the
      signature table via szFunc. If szFunc is NULL or the function
      isn't in the table, we fall back to emitting `default` for the
      missing slot (safe but less pretty).
*/
/* Resolve a `obj:Method(...)` SEND to the reftab key whose by-ref
   signature the arguments should match — the canonical method key
   `<Class>::<Class>__<Method>` when the receiver is a registered
   class, else NULL. NULL means "no signature": a dynamic/untypeable
   receiver dispatches dynamically in C# (no `ref` possible), and —
   crucially — we must NOT let the bare method name fall through to
   hb_csCallParam's file-static resolution, which would bind a proxy's
   `:TransactionHistory(aArr)` to a same-file static
   `TransactionHistory(cWiTrxId-byref, ...)` and mis-`ref` the args. */
/* `<Class>::<Class>__<Method>`, resolved up the INHERIT chain to the
   class whose row the reftab holds — a subclass without its own New
   constructs through its parent's, and `::Super:New(...)` may skip a
   level. Falls back to the direct key when no row is found. */
static const char * hb_csMethodKeyInChain( const char * szClass,
                                           const char * szMethod,
                                           char * szBuf, HB_SIZE nBuf )
{
   const char * szC = szClass;
   int i;

   for( i = 0; szC && s_pRefTab && i < 16; i++ )
   {
      hb_snprintf( szBuf, nBuf, "%s::%s__%s", szC, szC, szMethod );
      if( hb_csRowExists( szBuf ) )
         return szBuf;
      szC = hb_refTabClassParent( s_pRefTab, szC );
   }
   hb_snprintf( szBuf, nBuf, "%s::%s__%s", szClass, szClass, szMethod );
   return szBuf;
}

/* True when szKey names a DEFINED row — a function, method or typed
   member the scan registered. A stub the scan creates for a name it
   only marked or refined (a by-ref mark, a Self-member assignment) has
   no parameter count yet and is not a row: treating it as one turned
   every VAR into a method call (665 CS1955). */
static HB_BOOL hb_csRowExists( const char * szKey )
{
   return szKey && s_pRefTab && hb_refTabParamCount( s_pRefTab, szKey ) >= 0;
}

/* The row key of szMethod on szClass or the nearest ancestor declaring
   it, or NULL when none does (hb_csMethodKeyInChain falls back to the
   class's own key instead, which argument emission wants). */
static const char * hb_csClassMethodKey( const char * szClass,
                                         const char * szMethod,
                                         char * szBuf, HB_SIZE nBuf )
{
   const char * szC = szClass;
   int i;
   for( i = 0; szC && szMethod && s_pRefTab && i < 16; i++ )
   {
      /* a VAR / ACCESS / ASSIGN row is keyed `Class::member`; tried
         first so an ACCESS whose body is a METHOD definition (which
         Pass 1 registers as `Class::Class__member`) reads as the
         property it is */
      hb_snprintf( szBuf, nBuf, "%s::%s", szC, szMethod );
      if( hb_csRowExists( szBuf ) )
         return szBuf;
      hb_snprintf( szBuf, nBuf, "%s::%s__%s", szC, szC, szMethod );
      if( hb_csRowExists( szBuf ) )
         return szBuf;
      szC = hb_refTabClassParent( s_pRefTab, szC );
   }
   return NULL;
}

/* The receiver class hb_csSendRefKey last resolved (NULL when it could
   not) — the send emitter's member-name decisions read it. */
static const char * s_szSendRecvClass = NULL;

static const char * hb_csElemClass( PHB_EXPR pElem );   /* defined below */

static const char * hb_csSendHbType( PHB_EXPR pSend );   /* defined below */

static const char * hb_csSendRefKey( PHB_EXPR pObj, const char * szMethod,
                                     char * szBuf, HB_SIZE nBuf )
{
   const char * szClass = NULL;

   if( ! szMethod )
      return NULL;

   if( ! pObj )
      szClass = s_szCurrentClass[ 0 ] ? s_szCurrentClass : NULL;
   else if( pObj->ExprType == HB_ET_VARIABLE )
   {
      if( hb_stricmp( pObj->value.asSymbol.name, "Self" ) == 0 )
         szClass = s_szCurrentClass[ 0 ] ? s_szCurrentClass : NULL;
      else
      {
         const char * szT = hb_csArgVarType( pObj->value.asSymbol.name );
         if( szT && s_pRefTab && hb_refTabIsClass( s_pRefTab, szT ) )
            szClass = szT;
      }
   }
   else if( pObj->ExprType == HB_ET_SEND &&
            pObj->value.asMessage.szMessage )
   {
      const char * szT = hb_csArgVarType( pObj->value.asMessage.szMessage );
      if( szT && s_pRefTab && hb_refTabIsClass( s_pRefTab, szT ) )
         szClass = szT;
      else
      {
         /* a member declared a dynamic class whose name says nothing
            (`VAR oOrmTable AS CLASS SQLtTable`): its class, so a field no
            class declares reaches the instance's bag through
            ((dynamic)…), as off a local of that class */
         szT = hb_csSendHbType( pObj );
         if( szT && s_pRefTab && hb_refTabIsClass( s_pRefTab, szT ) &&
             hb_csClassIsDynamic( szT ) )
            szClass = szT;
      }
   }
   else if( pObj->ExprType == HB_ET_ARRAYAT )
   {
      /* an element of a declared array (`AS ARRAY OF CLASS X`): X, so a
         member only a subclass declares goes through (dynamic) as for any
         other receiver of X, rather than through the cast to X */
      const char * szT = hb_csElemClass( pObj );
      if( szT && s_pRefTab && hb_refTabIsClass( s_pRefTab, szT ) )
         szClass = szT;
   }
   else if( pObj->ExprType == HB_ET_FUNCALL &&
            pObj->value.asFunCall.pFunName &&
            pObj->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
            pObj->value.asFunCall.pFunName->value.asSymbol.name &&
            s_pRefTab &&
            hb_refTabIsClass( s_pRefTab,
                              pObj->value.asFunCall.pFunName->value.asSymbol.name ) )
   {
      /* `Class():Method(...)` — the receiver is the class constructor. */
      szClass = pObj->value.asFunCall.pFunName->value.asSymbol.name;
   }
   else if( pObj->ExprType == HB_ET_FUNCALL &&
            pObj->value.asFunCall.pFunName &&
            pObj->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
            pObj->value.asFunCall.pFunName->value.asSymbol.name &&
            s_pRefTab )
   {
      /* `GetsoEasiCdS():GetVoucher(...)` — a function returning the
         object: its reftab return type names the class. File-static
         row first, as hb_csCallParam does. */
      const char * szFn = pObj->value.asFunCall.pFunName->value.asSymbol.name;
      const char * szRet = NULL;
      if( hb_csIsFileStaticFunc( szFn ) && s_szFileBase[ 0 ] )
      {
         char szFnKey[ 256 ];
         hb_snprintf( szFnKey, sizeof( szFnKey ), "%s::%s", s_szFileBase, szFn );
         szRet = hb_refTabReturnType( s_pRefTab, szFnKey );
      }
      if( ! szRet )
         szRet = hb_refTabReturnType( s_pRefTab, szFn );
      if( szRet && hb_refTabIsClass( s_pRefTab, szRet ) )
         szClass = szRet;
   }

   s_szSendRecvClass = szClass;
   if( szClass )
      return hb_csMethodKeyInChain( szClass, szMethod, szBuf, nBuf );
   /* Unresolved receiver: return an empty sentinel, NOT the bare method
      name — hb_csEmitCallArgs treats "" as "no known signature" and
      emits every arg plainly. (A NULL szFunc would make hb_csCallParam
      fall back too, but "" is explicit and can't be confused with a
      real name.) */
   szBuf[ 0 ] = '\0';
   return szBuf;
}

/* Set by a send whose receiver's class is unknown, just before its
   arguments: the method row every class declaring the method shares
   (hb_refTabUniformMethodKey), so hb_csEmitCallArgs can name the
   arguments after an empty slot rather than pass NIL there. Consumed on
   entry, as the ref-shim map is, so nested calls do not inherit it. */
static const char * s_szGapNameKey = NULL;

/* Set with it when that row is a method of the class being emitted: the
   receiver is something else that answers the same message (a connector's
   proxy called from its wrapper's method of that name), so the row names
   the gaps but does not type the arguments. Consumed with the key. */
static HB_BOOL s_fGapOwnMethod = HB_FALSE;

/* Set by a function call (HB_ET_FUNCALL) just before its arguments:
   only a function has a short overload a call can bind, a method has
   none. Consumed on entry, as the ref-shim map is, so a nested send's
   arguments do not inherit it. */
static HB_BOOL s_fCallArgsFunc = HB_FALSE;

/* A call's bindings of a generic callee's type parameters, from its
   arguments' types as the emitter reads them (hb_astTypeParamBindArg; the
   scan binds the same through its type env). A literal says nothing: the
   binding types it. */
static void hb_csCallBind( const char * szFunc, PHB_EXPR pArg, const char ** aszBind )
{
   int iPos;

   memset( ( void * ) aszBind, 0, HB_AST_TYPEPARAMS * sizeof( const char * ) );
   for( iPos = 0; pArg && szFunc; pArg = pArg->pNext, iPos++ )
   {
      const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
      PHB_EXPR pEffective = pArg->ExprType == HB_ET_REFERENCE ?
                            pArg->value.asReference : pArg;
      if( pP && pP->fDeclType && hb_astTypeParamIn( pP->szType ) && pEffective &&
          pEffective->ExprType != HB_ET_NONE && pEffective->ExprType != HB_ET_NIL &&
          pEffective->ExprType != HB_ET_ARRAY )
         hb_astTypeParamBindArg( pP->szType,
                                 hb_astIsTypeParam( pP->szType ) &&
                                 hb_astIsWholeLiteral( pEffective ) ? "INTEGER" :
                                 hb_csExprHbType( pEffective ), aszBind );
   }
}

static void hb_csEmitCallArgs( const char * szFunc, PHB_EXPR pParms, FILE * yyc )
{
   PHB_EXPR pHead;
   PHB_EXPR pItem;
   int      nLastReal = -1;
   int      iPos;
   HB_BOOL  fFirst = HB_TRUE;
   HB_BOOL  fNamed = HB_FALSE;
   const char * aszBind[ HB_AST_TYPEPARAMS ];   /* a generic callee's, hb_csCallBind */
   /* Consume the ref-shim map set by the enclosing brace block, then
      clear it so nested funcall args don't inherit it. iShimBase names
      the temps this call's shimmed slots refer to. */
   const HB_BOOL * aShim = s_aRefShim;
   int            iShimBase = s_iRefShimBase;
   const char *   szGapKey = s_szGapNameKey;
   HB_BOOL        fGapOwn = s_fGapOwnMethod;
   HB_BOOL        fFuncCall = s_fCallArgsFunc;
   /* The callee's reftab row: a file-static function's own
      `file::func`, else the bare name (resolved below). */
   const char *   szRow = szFunc;
   char           szRowKey[ 256 ];
   s_aRefShim = NULL;
   s_szGapNameKey = NULL;
   s_fGapOwnMethod = HB_FALSE;
   s_fCallArgsFunc = HB_FALSE;

   if( ! pParms )
      return;

   if( pParms->ExprType == HB_ET_LIST ||
       pParms->ExprType == HB_ET_ARGLIST ||
       pParms->ExprType == HB_ET_MACROARGLIST )
      pHead = pParms->value.asList.pExprList;
   else
      pHead = pParms;
   hb_csCallBind( szFunc, pHead, aszBind );

   /* Pass 1: find the last index that holds a real (non-HB_ET_NONE)
      argument. Everything past that is a trailing default and gets
      dropped. */
   for( pItem = pHead, iPos = 0; pItem; pItem = pItem->pNext, iPos++ )
   {
      if( pItem->ExprType != HB_ET_NONE )
         nLastReal = iPos;
   }

   /* Arguments past the declared count: Harbour ignores them at run
      time and the scan walk has warned (W0018), so emit what the C#
      signature takes and the call compiles as the Harbour one runs.
      Variadic and called-with-spread callees take any trailing list;
      an unresolved callee (no row, or the "" sentinel) is left alone. */
   if( szFunc && *szFunc && s_pRefTab )
   {
      /* The same row hb_csCallParam reads per slot: a free-function
         call arrives here under its bare name, and a file-static
         function shadowing a public one elsewhere has its own row
         `file::func`. Counting against the bare name once dropped 23
         of rmio2700's 27 RoomCharge arguments — the public RoomCharge
         takes four. */
      int nDeclared;
      if( hb_csIsFileStaticFunc( szFunc ) && s_szFileBase[ 0 ] )
      {
         hb_snprintf( szRowKey, sizeof( szRowKey ), "%s::%s", s_szFileBase, szFunc );
         if( hb_refTabParamCount( s_pRefTab, szRowKey ) >= 0 )
            szRow = szRowKey;
      }
      nDeclared = hb_refTabParamCount( s_pRefTab, szRow );
      if( nDeclared >= 0 && nLastReal >= nDeclared &&
          ! hb_refTabIsVariadic( s_pRefTab, szRow ) &&
          ! hb_refTabIsCalledVarargs( s_pRefTab, szRow ) )
         nLastReal = nDeclared - 1;
   }

   if( nLastReal < 0 )
      return;   /* empty arg list or all HB_ET_NONE */

   /* Pass 2: emit each slot. C# can't omit a `ref` param, and a
      by-value param sitting before a ref isn't given a `= default`, so
      for a callee with any by-ref param we PAD every omitted slot up
      to the last ref instead of dropping it (CS7036) or emitting a
      named arg that skips it: an omitted ref becomes
      `ref HbDiscard<T>.Value` (a throwaway that is C#'s default, Harbour's
      NIL, each time it is passed, and whose write-back the Harbour
      caller discarded anyway), an omitted by-value becomes
      `default` — or `default(T?)`, i.e. null, when the callee declares
      a default for that value slot (reftab `D`): it then takes the slot
      nullable at the boundary and normalises, and the value-type zero
      would silently replace the declared value. Slots past the last
      ref are defaulted in the canonical, so a gap there flips the later
      real slots into named-arg form and trailing omissions are simply
      dropped — same as a non-ref callee. */
   {
      int iLastRef = -1;
      int iEnd, j;
      const HB_REFPARAM * pRP;
      for( j = 0; ( pRP = hb_csCallParam( szFunc, j ) ) != NULL; j++ )
         if( pRP->fByRef )
            iLastRef = j;
      iEnd = ( iLastRef > nLastReal ) ? iLastRef : nLastReal;
      /* A function call whose arguments stop before the first ref slot
         binds the short overload (hb_csShortOverloadFirstRef): emitted
         as written, an inner gap `default(T?)` as below, nothing
         padded after the last real argument. */
      if( fFuncCall && nLastReal < hb_csShortOverloadFirstRef( szRow ) )
         iEnd = nLastReal;

      pItem = pHead;
      for( iPos = 0; iPos <= iEnd; iPos++ )
      {
         PHB_EXPR pArg = pItem;   /* NULL once past the source arg list */

         if( ! pArg || pArg->ExprType == HB_ET_NONE )
         {
            /* Omitted slot. */
            if( iLastRef >= 0 && iPos <= iLastRef )
            {
               const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
               if( ! fFirst )
                  fprintf( yyc, ", " );
               fFirst = HB_FALSE;
               {
                  /* Match the canonical's per-slot type exactly so the
                     `ref` binds (C# ref is invariant) and so a `default`
                     literal has an explicit target type — a bare
                     `default` in an overloaded/dynamic call has none
                     (CS8716). */
                  const char * szSlot = NULL;
                  const char * szCs;
                  if( pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
                     szSlot = hb_astTypeParamSubst( pP->szType, aszBind );
                  if( ! szSlot )
                     szSlot = hb_astInferType( pP ? pP->szName : NULL, NULL );
                  szCs = ( pP && pP->szNetType ) ? pP->szNetType
                                                 : hb_csTypeMap( szSlot );
                  if( pP && pP->fOut )
                     fprintf( yyc, "out _" );   /* a .NET method's out: discarded */
                  else if( pP && pP->fByRef &&
                      ! hb_csParamElidesArrayRef( szFunc, iPos ) )
                     fprintf( yyc, "ref HbDiscard<%s%s>.Value",
                              szCs, pP->fNilable ? "?" : "" );
                  else
                     fprintf( yyc, "default(%s%s)", szCs,
                              pP && ( pP->fNilable ||
                                      ( pP->fDeclDefault &&
                                        hb_csIsValueType( szSlot ) ) )
                                 ? "?" : "" );
               }
            }
            else if( hb_csCallParam( szFunc, iPos ) )
               fNamed = HB_TRUE;   /* gap; next real slot emits named */
            else if( szGapKey && hb_refTabParam( s_pRefTab, szGapKey, iPos ) )
               /* an untyped receiver, but one signature everywhere the
                  method is declared: named as a typed receiver's are.
                  NIL here fails a value-typed slot (`decimal nNext`)
                  that the empty slot's declared default would fill. */
               fNamed = HB_TRUE;
            else
            {
               /* No signature to name the later slots from (unresolved
                  receiver, RTL routine, or a slot past the declared
                  count): pass the gap as null — Harbour's NIL — rather
                  than drop it and let the later arguments slide left. */
               if( ! fFirst )
                  fprintf( yyc, ", " );
               fFirst = HB_FALSE;
               fprintf( yyc, "null" );
            }
            if( pItem )
               pItem = pItem->pNext;
            continue;
         }

         if( ! fFirst )
            fprintf( yyc, ", " );
         fFirst = HB_FALSE;

         if( fNamed )
         {
            const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
            if( ! pP && szGapKey )
               pP = hb_refTabParam( s_pRefTab, szGapKey, iPos );
            if( pP && pP->szName && pP->szName[ 0 ] )
               fprintf( yyc, "%s: ", pP->szName );
            /* If we can't find the name the emission falls back to
               positional — only correct if no more gaps follow.
               Unknown functions aren't in the table. */
         }

         /* Shimmed slot: the enclosing block declared a temp of the
            parameter's type seeded from the lvalue (named by
            hb_csShimTempName) — pass it by ref; hb_csEmitShimWriteback
            copies it back afterwards. */
         if( aShim && iPos < HB_CS_MAXSHIM && aShim[ iPos ] )
         {
            char szName[ 96 ];
            const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
            fprintf( yyc, "%s %s", ( pP && pP->fOut ) ? "out" : "ref",
                     hb_csShimTempName( pArg, iShimBase, iPos, szName,
                                        sizeof( szName ) ) );
            pItem = pItem->pNext;
            continue;
         }

         if( pArg->ExprType == HB_ET_FUNREF && pArg->value.asSymbol.name )
         {
            /* `@Name()` for a parameter declared `AS FUNCTION Model` */
            const HB_REFPARAM * pP = szFunc ? hb_csCallParam( szFunc, iPos ) : NULL;
            const char * szModel = pP ? hb_csFuncModel( pP->szType ) : NULL;
            if( szModel )
            {
               hb_csEmitFunRefAs( szModel, pArg->value.asSymbol.name, yyc );
               pItem = pItem->pNext;
               continue;
            }
         }

         if( pArg->ExprType == HB_ET_VARREF )
         {
            /* `@aArr` to a non-reassigned array param: emit plain (no
               ref) — element mutation propagates through the reference.
               A .NET method's out parameter (--extern= table) takes
               `out`: Harbour has one by-reference mechanism, C# two. */
            const HB_REFPARAM * pP = szFunc ? hb_csCallParam( szFunc, iPos ) : NULL;
            if( pP && pP->fOut )
               fprintf( yyc, "out " );
            else if( ! ( szFunc && hb_csParamElidesArrayRef( szFunc, iPos ) ) )
               fprintf( yyc, "ref " );
         }
         else if( szFunc && pArg->ExprType != HB_ET_REFERENCE )
         {
            /* A non-`@` argument into a by-ref param — a plain variable,
               a member access, a literal, an expression. In Harbour this
               is by value: a variable is NOT written back, the other
               shapes have nowhere to write to. The statement-level shim
               block handles the shapes it collected (aShim above); this
               inline form covers the rest, notably a WHILE or ELSEIF
               condition where no block can be placed and hoisting would
               evaluate the call once (CS1620). C# forces a `ref` (the
               slot emitted ref for the `@` callers), so bind a
               throwaway seeded with the argument's value:
               `ref HbDiscard<T>.Seed(x)` gives the callee x as input
               and discards its write-back — faithful by-value
               semantics (`ref x` here would write back, the silent
               divergence W0020 warns about). A non-reassigned array
               param emits plain (element mutation flows through the
               reference), so no shim there. */
            const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
            if( pP && pP->fOut )
            {
               /* a value into a .NET method's out: it reads none, and
                  Harbour's caller sees nothing back */
               fprintf( yyc, "out _" );
               pItem = pItem->pNext;
               continue;
            }
            if( pP && pP->fByRef &&
                ! hb_csParamElidesArrayRef( szFunc, iPos ) )
            {
               const char * szSlot =
                  ( pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
                     ? pP->szType
                     : hb_astInferType( pP->szName, NULL );
               const char * szCs = pP->szNetType ? pP->szNetType
                                                 : hb_csTypeMap( szSlot );
               /* `dynamic` can't be a generic holder here: Seed's ref
                  return would bind dynamically and CS1510. `object` is
                  the same at runtime and ref-compatible with a
                  `ref dynamic` parameter. */
               HB_BOOL fDynSlot = hb_stricmp( szCs, "dynamic" ) == 0;
               const char * szHold = fDynSlot ? "object" : szCs;
               const char * szNil = pP->fNilable ? "?" : "";
               /* Cast the argument ONLY when it is itself dynamic-typed
                  — a dynamic argument makes Seed dynamically-dispatched
                  (CS1510), and the cast to the holder type forces static
                  binding (a runtime convert). A concrete-typed argument
                  binds statically already; casting it would turn a real
                  type mismatch (wrong arg vs the slot) from the usual
                  CS1503/1620 into a spurious CS0030. */
               const char * szArgT = ( pArg->ExprType == HB_ET_VARIABLE )
                  ? hb_csArgVarType( pArg->value.asSymbol.name ) : NULL;
               HB_BOOL fArgDyn = ! szArgT ||
                  hb_stricmp( hb_csTypeMap( szArgT ), "dynamic" ) == 0;
               fprintf( yyc, "ref HbDiscard<%s%s>.Seed(", szHold, szNil );
               if( pP->szNetType )
               {
                  fprintf( yyc, "checked((%s)(", szHold );
                  hb_csEmitExpr( pArg, yyc, HB_FALSE );
                  fprintf( yyc, ")))" );
                  pItem = pItem->pNext;
                  continue;
               }
               if( fArgDyn )
                  fprintf( yyc, "(%s%s)(", szHold, szNil );
               hb_csEmitExpr( pArg, yyc, HB_FALSE );
               if( fArgDyn )
                  fprintf( yyc, ")" );
               fprintf( yyc, ")" );
               pItem = pItem->pNext;
               continue;
            }
         }
         /* `base.M(...)` is bound statically and cannot be when an
            argument is dynamic (CS1971): a dynamic-typed variable is cast
            to the parent slot's type — `object` for a dynamic slot, which
            binds statically and converts to `dynamic` for free. Only a
            variable can be typed here; a concrete-typed one is left
            alone so a real mismatch still reads as CS1503. A #define
            (`DLGTYPEBMP`) is a variable to the AST but a typed constant
            in C# (`DialogConst.DLGTYPEBMP`), and takes no cast. */
         if( s_fBaseCallArgs && pArg->ExprType == HB_ET_VARIABLE &&
             ! hb_defineMapLookupType( pArg->value.asSymbol.name ) )
         {
            const char * szArgT = hb_csArgVarType( pArg->value.asSymbol.name );
            if( ! szArgT || hb_stricmp( hb_csTypeMap( szArgT ), "dynamic" ) == 0 )
            {
               const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
               const char * szCs = "dynamic";   /* no row: `object` is always safe */
               HB_BOOL fDynSlot;
               if( pP )
                  szCs = hb_csTypeMap(
                     ( pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
                        ? pP->szType : hb_astInferType( pP->szName, NULL ) );
               fDynSlot = hb_stricmp( szCs, "dynamic" ) == 0;
               fprintf( yyc, "(%s%s)", fDynSlot ? "object" : szCs,
                        ( ! fDynSlot && pP && pP->fNilable ) ? "?" : "" );
            }
         }
         /* A long slot (an `i` parameter) takes a Harbour number, which
            C# cannot narrow from decimal on its own: cast it, as a write
            into an `i` local is. */
         if( szFunc )
         {
            const HB_REFPARAM * pP = hb_csCallParam( szFunc, iPos );
            /* A receiver whose class the reftab does not know (a table
               model, `oTableIndexTable:GoTo( nRecNo )`) leaves szFunc ""
               — the row every class declaring the method shares types
               the slot, as it names a gap */
            const HB_REFPARAM * pCast = ( ! pP && szGapKey && ! fGapOwn )
               ? hb_refTabParam( s_pRefTab, szGapKey, iPos ) : pP;
            if( pP && ! pP->fByRef && pP->szNetType )
            {
               /* A .NET method's int / uint takes the program's long
                  narrowed: checked, so a value that does not fit throws
                  where an unchecked cast would wrap. */
               fprintf( yyc, "checked((%s)(", pP->szNetType );
               hb_csEmitExpr( pArg, yyc, HB_FALSE );
               fprintf( yyc, "))" );
               pItem = pItem->pNext;
               continue;
            }
            if( pCast && ! pCast->fByRef && ! pCast->fNilable && pCast->szType &&
                hb_stricmp( pCast->szType, "INTEGER" ) == 0 &&
                hb_csNeedsIntCast( pArg ) )
            {
               fprintf( yyc, "(long)(" );
               hb_csEmitExpr( pArg, yyc, HB_FALSE );
               fprintf( yyc, ")" );
               pItem = pItem->pNext;
               continue;
            }
            /* a block parameter that is a delegate (BLOCK<…>, plan C19):
               the block as that delegate. One made by the same literal is
               passed as it is; any other block is called through one of
               the parameter's shape (HbRuntime's BlockAs) */
            if( pCast && ! pCast->fByRef && pCast->szType &&
                strncmp( pCast->szType, "BLOCK<", 6 ) == 0 &&
                pArg->ExprType != HB_ET_NIL )
            {
               const char * szSlot = hb_csTypeMap( pCast->szType );
               HB_BOOL fSame = HB_FALSE;
               /* a literal the emitter makes that very delegate */
               if( pArg->ExprType == HB_ET_CODEBLOCK &&
                   ( pArg->value.asCodeblock.flags & HB_BLOCK_VPARAMS ) == 0 )
               {
                  const char * aszHb[ HB_CS_MAXCBPARAMS ];
                  char szOwn[ 512 ];
                  hb_csBlockSig( pArg, NULL, 0, aszHb, szOwn, sizeof( szOwn ) );
                  fSame = strcmp( szOwn, szSlot ) == 0;
               }
               if( ! fSame )
                  fprintf( yyc, "BlockAs<%s>(", szSlot );
               hb_csEmitExpr( pArg, yyc, HB_FALSE );
               if( ! fSame )
                  fprintf( yyc, ")" );
               pItem = pItem->pNext;
               continue;
            }
            /* a whole literal for a parameter that is T itself is a long,
               as the program's whole numbers are: C# would make T an int
               of `0` */
            if( pP && pP->fDeclType && hb_astIsTypeParam( pP->szType ) &&
                hb_astIsWholeLiteral( pArg ) )
            {
               PHB_EXPR pNum = pArg->ExprType == HB_EO_NEGATE ?
                               pArg->value.asOperator.pLeft : pArg;
               {
                  fprintf( yyc, "%s%" HB_PF64 "dL", pNum == pArg ? "" : "-",
                           pNum->value.asNum.val.l );
                  pItem = pItem->pNext;
                  continue;
               }
            }
            /* a parameter named or declared a subclass given its parent
               (by value only: a `ref` slot cannot take a cast) */
            if( pP && ! pP->fByRef )
            {
               /* a generic parameter's ARRAY<T>: the list this call binds
                  T to, so a literal is that list */
               const char * szSlot = hb_astTypeParamSubst( pP->szType, aszBind );
               const char * szDown = hb_csDowncastTo( szSlot, pArg );
               if( szDown )
                  fprintf( yyc, "(%s)", szDown );
               hb_csExpectLiteral( szSlot, pArg );
            }
         }
         /* A block AScan / AEval / ASort hands each element to: its first
            parameter (both of ASort's) is an element of the array scanned,
            whose type a declared array gives (hb_csBlockSig) */
         if( pArg->ExprType == HB_ET_CODEBLOCK && szFunc && pHead != pArg )
         {
            int nElem = 0;
            if( iPos == 1 && ( hb_stricmp( szFunc, "AScan" ) == 0 ||
                               hb_stricmp( szFunc, "hb_AScan" ) == 0 ||
                               hb_stricmp( szFunc, "AEval" ) == 0 ) )
               nElem = 1;
            else if( iPos == 3 && hb_stricmp( szFunc, "ASort" ) == 0 )
               nElem = 2;
            if( nElem )
            {
               s_szCbElemType = hb_csExprElemType( pHead );
               s_nCbElemParams = s_szCbElemType ? nElem : 0;
            }
         }
         /* AAdd( a, { … } ), AFill( a, { … } ), hb_AIns( a, n, { … } ): the
            value goes into the array, so a literal takes the array's
            element type (a record's constructor, plan C12) */
         if( szFunc && pHead != pArg && pArg->ExprType == HB_ET_ARRAY &&
             ( ( iPos == 1 && ( hb_stricmp( szFunc, "AAdd" ) == 0 ||
                                hb_stricmp( szFunc, "AFill" ) == 0 ) ) ||
               ( iPos == 2 && hb_stricmp( szFunc, "hb_AIns" ) == 0 ) ) )
            hb_csExpectLiteral( hb_csExprElemType( pHead ), pArg );
         /* hb_HSet( h, k, { … } ): the value under a typed hash's value type */
         if( szFunc && pHead != pArg && iPos == 2 &&
             hb_stricmp( szFunc, "hb_HSet" ) == 0 )
            hb_csExpectLiteral( hb_astHashValueType( hb_csExprHbType( pHead ) ), pArg );
         /* hb_default( @a, { … } ), hb_defaultValue( x, { … } ): the default
            is the value's own type, hb_default<T>( ref T, T ) taking one T
            and hb_defaultValue()'s dynamic result going where the value's
            type does (a List<long> for `ai`) */
         if( szFunc && pHead != pArg && iPos == 1 && pArg->ExprType == HB_ET_ARRAY &&
             ( hb_stricmp( szFunc, "hb_default" ) == 0 ||
               hb_stricmp( szFunc, "hb_defaultValue" ) == 0 ) )
            hb_csExpectLiteral( hb_csExprHbType( pHead->ExprType == HB_ET_REFERENCE ?
                                                 pHead->value.asReference : pHead ), pArg );
         hb_csEmitExpr( pArg, yyc, HB_FALSE );
         s_szCbElemType = NULL;
         s_nCbElemParams = 0;
         pItem = pItem->pNext;
      }
   }
}

/* ---- Function pointers declared `AS FUNCTION <Name>` (FUNC<Name>) ---- */

/* The model function of a FUNC<Name> type, in its declared spelling, when
   it can be a delegate: a function the program defines, none of whose
   parameters is passed by reference (a Func<> has none). NULL otherwise,
   and the pointer is the untyped one it was. */
static const char * hb_csFuncModel( const char * szType )
{
   static char s_szModel[ 160 ];
   const char * szCanon;
   HB_SIZE n;
   int i, nParams;

   if( ! szType || strncmp( szType, "FUNC<", 5 ) != 0 || ! s_pRefTab )
      return NULL;
   n = strlen( szType + 5 );
   if( n < 2 || n > sizeof( s_szModel ) )
      return NULL;
   memcpy( s_szModel, szType + 5, n - 1 );
   s_szModel[ n - 1 ] = '\0';
   if( ! hb_refTabIsDefinedFunc( s_pRefTab, s_szModel ) )
      return NULL;
   szCanon = hb_refTabFuncCanon( s_pRefTab, s_szModel );
   if( szCanon )
      hb_strncpy( s_szModel, szCanon, sizeof( s_szModel ) - 1 );
   nParams = hb_refTabParamCount( s_pRefTab, s_szModel );
   for( i = 0; i < nParams; i++ )
      if( hb_refTabIsRef( s_pRefTab, s_szModel, i ) &&
          ! hb_csParamElidesArrayRef( s_szModel, i ) )
         return NULL;
   return s_szModel;
}

/* The C# type of parameter iPos of the model, as its declaration has it */
static const char * hb_csFuncModelParamType( const char * szModel, int iPos )
{
   const HB_REFPARAM * pP = hb_refTabParam( s_pRefTab, szModel, iPos );
   const char * szSlot = ( pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
                         ? pP->szType : NULL;
   if( ! szSlot && pP && pP->szName )
      szSlot = hb_astInferType( pP->szName, NULL );
   return hb_csTypeMap( szSlot );
}

/* The delegate a FUNC<Name> is: Func<P1, ..., R> of the model's parameter
   and return types, Action<P1, ...> for a procedure */
static const char * hb_csDelegateType( const char * szModel )
{
   static char s_aBuf[ 4 ][ 512 ];
   static int  s_iBuf = 0;
   char * szBuf = s_aBuf[ s_iBuf++ & 3 ];
   HB_BOOL fProc = hb_refTabIsProcedure( s_pRefTab, szModel );
   int nParams = hb_refTabParamCount( s_pRefTab, szModel );
   int i;
   HB_SIZE n;

   if( fProc && nParams == 0 )
      return "Action";
   n = hb_snprintf( szBuf, 512, fProc ? "Action<" : "Func<" );
   for( i = 0; i < nParams; i++ )
      n += hb_snprintf( szBuf + n, 512 - n, "%s%s", i ? ", " : "",
                        hb_csFuncModelParamType( szModel, i ) );
   if( ! fProc )
   {
      const char * szRet = hb_refTabReturnType( s_pRefTab, szModel );
      n += hb_snprintf( szBuf + n, 512 - n, "%s%s", nParams ? ", " : "",
                        szRet ? hb_csTypeMap( szRet ) : "dynamic" );
   }
   hb_snprintf( szBuf + n, 512 - n, ">" );
   return szBuf;
}

/* `@Name()` given to a pointer declared FUNC<Model>: a lambda of the
   model's parameters that calls Name, which C# converts to the delegate
   and refuses when Name does not take them or return what the model does */
static void hb_csEmitFunRefAs( const char * szModel, const char * szName, FILE * yyc )
{
   char szMangled[ 256 ];
   const char * szCanon;
   int nParams = hb_refTabParamCount( s_pRefTab, szModel );
   int i;

   fprintf( yyc, "(" );
   for( i = 0; i < nParams; i++ )
      fprintf( yyc, "%sa%d", i ? ", " : "", i + 1 );
   fprintf( yyc, ") => " );
   if( hb_csIsFileStaticFunc( szName ) )
      fprintf( yyc, "%s", hb_csMangleStaticFunc( szName, szMangled, sizeof( szMangled ) ) );
   else if( hb_refTabIsDefinedFunc( s_pRefTab, szName ) && hb_refTabFuncCanon( s_pRefTab, szName ) )
      fprintf( yyc, "Program.%s", hb_refTabFuncCanon( s_pRefTab, szName ) );
   else if( ( szCanon = hb_csHbxCanon( szName ) ) != NULL )
   {
      const char * szLib = hb_hbxCanonLibrary( szCanon );
      char szClass[ 64 ];
      if( szLib )
         fprintf( yyc, "%s.%s", hb_csLibraryClass( szLib, szClass, sizeof( szClass ) ), szCanon );
      else
         fprintf( yyc, "HbRuntime.%s", szCanon );
   }
   else
      fprintf( yyc, "%s", szName );
   fprintf( yyc, "(" );
   for( i = 0; i < nParams; i++ )
      fprintf( yyc, "%sa%d", i ? ", " : "", i + 1 );
   fprintf( yyc, ")" );
}

/* ---- Type mapping ---- */

static const char * hb_csTypeMap( const char * szHbType )
{
   if( ! szHbType || hb_stricmp( szHbType, "USUAL" ) == 0 )
      return "dynamic";
   if( hb_stricmp( szHbType, "NUMERIC" ) == 0 )
      return "decimal";
   if( hb_stricmp( szHbType, "INTEGER" ) == 0 ||
       hb_stricmp( szHbType, "int" ) == 0 )
      /* Harbour's integral type is 64-bit; emitting Int32 only
         manufactured width distinctions Harbour doesn't have (a
         len-9 vs len-10 def field, int-vs-long #define tiers). ALL
         integrals are C# long (Alex's ruling, 2026-07-10): long
         widens to decimal implicitly, indexes arrays natively, and
         BCL int-only call sites already receive explicit casts.
         "int" is the legacy source-side `as int` member spelling —
         same meaning, superseded by AS INTEGER. */
      return "long";
   if( hb_stricmp( szHbType, "STRING" ) == 0 ||
       hb_stricmp( szHbType, "CHARACTER" ) == 0 )
      return "string";
   if( hb_stricmp( szHbType, "LOGICAL" ) == 0 )
      return "bool";
   if( hb_stricmp( szHbType, "DATE" ) == 0 )
      return "DateOnly";
   if( hb_stricmp( szHbType, "TIMESTAMP" ) == 0 )
      return "DateTime";
   if( hb_stricmp( szHbType, "OBJECT" ) == 0 )
      /* Harbour's `OBJECT` means "any object receiving dynamic
         message dispatch" — messages resolve at runtime, not compile
         time. The closest C# equivalent is `dynamic`, not `object`:
         `object` blocks member access without a cast, which CS1061s
         the entire `oFoo:Bar()` pattern. `dynamic` defers binding to
         the DLR, matching Harbour's semantics and letting Hungarian
         `oX` parameters work without the reftab having to refine
         every slot to a concrete class. */
      return "dynamic";
   if( strncmp( szHbType, "BLOCK<", 6 ) == 0 )
   {
      /* a block parameter with the signature its callers' blocks have
         (BLOCK<P1,…|R>, hb_astBlockLiteralSig): Func<P1, …, R>, a result
         that is not a logical `dynamic` */
      static char s_aBlock[ 4 ][ 512 ];
      static int  s_iBlock = 0;
      char * szBuf = s_aBlock[ s_iBlock++ & 3 ];
      const char * p = szHbType + 6;
      const char * pBar = strrchr( szHbType, '|' );
      HB_SIZE nOff = hb_snprintf( szBuf, sizeof( s_aBlock[ 0 ] ), "Func<" );

      if( ! pBar )
         return "dynamic";
      while( p < pBar )
      {
         char szOne[ 160 ];
         const char * q = p;
         int iDepth = 0;
         HB_SIZE nLen;
         while( q < pBar && ( *q != ',' || iDepth > 0 ) )
         {
            if( *q == '<' )
               iDepth++;
            else if( *q == '>' )
               iDepth--;
            q++;
         }
         nLen = ( HB_SIZE ) ( q - p );
         if( nLen >= sizeof( szOne ) )
            return "dynamic";
         memcpy( szOne, p, nLen );
         szOne[ nLen ] = '\0';
         nOff += hb_snprintf( szBuf + nOff, sizeof( s_aBlock[ 0 ] ) - nOff, "%s, ",
                              hb_csTypeMap( szOne ) );
         p = q < pBar ? q + 1 : q;
      }
      hb_snprintf( szBuf + nOff, sizeof( s_aBlock[ 0 ] ) - nOff, "%s>",
                   strncmp( pBar + 1, "LOGICAL", 7 ) == 0 ? "bool" : "dynamic" );
      return szBuf;
   }
   if( strncmp( szHbType, "FUNC<", 5 ) == 0 )
   {
      /* a function pointer declared `AS FUNCTION Name`: the delegate of
         Name's signature, or the untyped pointer when it cannot be one */
      const char * szModel = hb_csFuncModel( szHbType );
      return szModel ? hb_csDelegateType( szModel ) : "dynamic";
   }
   if( hb_astIsFixedType( szHbType ) )
   {
      /* FIXED<T> (plan C12): an array that never grows or shrinks, so a C#
         array of its element type, a record's class or a scalar's */
      static char s_aFixed[ 4 ][ 160 ];
      static int  s_iFixed = 0;
      char * szBuf = s_aFixed[ s_iFixed++ & 3 ];
      hb_snprintf( szBuf, sizeof( s_aFixed[ 0 ] ), "%s[]",
                   hb_csTypeMap( hb_astArrayElemType( szHbType ) ) );
      return szBuf;
   }
   if( hb_astIsTypeParam( szHbType ) )
   {
      /* a generic function's T by itself */
      static char s_aBare[ 4 ][ 2 ];
      static int  s_iBare = 0;
      char * szBuf = s_aBare[ s_iBare++ & 3 ];
      szBuf[ 0 ] = szHbType[ 0 ];
      szBuf[ 1 ] = '\0';
      return szBuf;
   }
   if( hb_astTypeParamOf( szHbType ) )
   {
      /* a generic function's ARRAY<T> (plan C12): List<T>, T its own */
      static char s_aParam[ 4 ][ 16 ];
      static int  s_iParam = 0;
      char * szBuf = s_aParam[ s_iParam++ & 3 ];
      hb_snprintf( szBuf, sizeof( s_aParam[ 0 ] ), "List<%c>",
                   hb_astTypeParamOf( szHbType ) );
      return szBuf;
   }
   if( hb_astIsTypedList( szHbType ) )
   {
      /* an array of strings, or of such arrays (plan C12): List<string>,
         List<List<string>>, grown in place as any other array is */
      static char s_aList[ 4 ][ 160 ];
      static int  s_iList = 0;
      char * szBuf = s_aList[ s_iList++ & 3 ];
      hb_snprintf( szBuf, sizeof( s_aList[ 0 ] ), "List<%s>",
                   hb_csTypeMap( hb_astArrayElemType( szHbType ) ) );
      return szBuf;
   }
   if( hb_astIsArrayType( szHbType ) )
      /* ARRAY, and ARRAY<T> (a declared element type, which only types
         the reads: hb_csExprElemType). One object every holder shares, grown in place by AAdd() and
         ASize() as Harbour's is (HbRuntime.Arrays.cs); a C# array was
         reallocated, and a holder other than the one passed by ref
         never saw the change. */
      return "List<dynamic>";
   if( hb_astHashValueType( szHbType ) )
   {
      /* HASHC<T> / HASHN<T> (`AS HASH OF …`, `AS INTEGER HASH OF …`): the
         values typed, so the dictionary is; the keys by the kind */
      static char s_aHash[ 4 ][ 200 ];
      static int  s_iHash = 0;
      char * szBuf = s_aHash[ s_iHash++ & 3 ];
      hb_snprintf( szBuf, sizeof( s_aHash[ 0 ] ), "OrderedDictionary<%s, %s>",
                   hb_csHashKeyCsFor( szHbType ),
                   hb_csTypeMap( hb_astHashValueType( szHbType ) ) );
      return szBuf;
   }
   if( hb_stricmp( szHbType, "HASH"  ) == 0 ||
       hb_stricmp( szHbType, "HASHC" ) == 0 )
      /* A Harbour hash keeps its keys in the order they were added
         (HB_HASH_KEEPORDER, the default), deletes included; a .NET
         Dictionary reuses a deleted key's slot, so the hash is .NET 9's
         OrderedDictionary (Alex, 2026-09-19), whose positions also
         serve hb_HKeyAt / hb_HPos. Keys-unknown HASH defaults to string
         keys — the dominant population. HASHN (numeric keys, inferred
         from key-typed literals or subscript usage) is keyed by long:
         EasiPOS's are all integer ids (Alex), and the subscript casts
         the key (see HB_ET_ARRAYAT). */
      return "OrderedDictionary<string, dynamic>";
   if( hb_stricmp( szHbType, "HASHN" ) == 0 )
      return "OrderedDictionary<long, dynamic>";
   if( hb_stricmp( szHbType, "BLOCK" ) == 0 ||
       /* `AS CODEBLOCK` — the formal declared-type spelling; same
          dynamic mapping as the reftab's BLOCK. */
       hb_stricmp( szHbType, "CODEBLOCK" ) == 0 )
      return "dynamic";
   /* A dynamic class (one that sends ::&(name), SQLtTable) is its own
      type like any other: its declared members and methods are checked
      when C# builds, and a member no declaration names goes through
      `((dynamic)recv)` at the send (hb_csClassIsDynamic), reaching the
      instance's HbDynamicObject bag. It was `dynamic` wherever it
      appeared, which unchecked every use to let the few undeclared ones
      compile. */
   /* TOleAuto is HbRuntime's COM-automation wrapper; its .New()
      returns a dynamic COM proxy whose member names (Fields, Open,
      CursorLocation, MoveNext, …) are defined by the instantiated
      ProgID at runtime, not on the stub. Widening to `dynamic` at
      every use site lets the COM call sites compile. */
   if( hb_stricmp( szHbType, "TOleAuto" ) == 0 )
      return "dynamic";
   /* A .NET class the --extern= table declares (a COM connector's .NET build)
      is its C# type name: `EasiSI` is `EasiPos.EasiSI.EasiSI`. */
   {
      const char * szCs = hb_refTabExternCsName( s_pRefTab, szHbType );
      if( szCs )
         return szCs;
   }
   /* Otherwise a specific class name — pass through as-is */
   return szHbType;
}

/* A MODULE FRIENDLY class (s_fCurrentClassFriendly) lets the functions of
   its own file use its PROTECTED and HIDDEN members: ormsql.prg's
   PreparedSeek() reads SQLtTable's hSeekStmts. The transpiled file's
   functions sit in Program, so the nearest C# is `internal` alongside the
   member's own scope: the whole program is one assembly. */
static HB_BOOL s_fCurrentClassFriendly = HB_FALSE;

static const char * hb_csScopeStr( int iScope )
{
   switch( iScope )
   {
      case HB_AST_SCOPE_PROTECTED:
         return s_fCurrentClassFriendly ? "protected internal" : "protected";
      case HB_AST_SCOPE_HIDDEN:
         return s_fCurrentClassFriendly ? "internal" : "private";
      default:
         return "public";
   }
}

/* Translate a Harbour INIT value string to C# syntax.
   Returns a static buffer — use immediately or copy. */
/* Textual translation of a Harbour INLINE-method body into C#. The
   body comes from hb_clsCollectLine (the class parser captures
   everything after the INLINE keyword verbatim), so we re-walk it
   character by character applying the minimum-viable substitutions:
     ::name       → this.name          (Self:member shorthand)
     :=           → =                  (Harbour assignment)
     .T./.t./.F./.f. → true/false      (logical literals, word-bounded)
     a[ n ]       → a[I(n)]            (an array subscript, rebased)
   Anything else passes through. The result is C# source; the caller
   decides between expression-body (`=> expr`) and block-body (for
   sequence expressions with top-level commas — this helper does not
   try to split; see hb_csInlineHasTopLevelComma). Buffer is 1 KB which
   covers every INLINE body seen in the easipos corpus. */
static HB_BOOL hb_csInlineIsIdCh( char c )
{
   return ( c >= 'A' && c <= 'Z' ) || ( c >= 'a' && c <= 'z' ) ||
          ( c >= '0' && c <= '9' ) || c == '_';
}

/* True if szId names one of the comma-separated INLINE method
   parameters in szParams (case-insensitive — Harbour identifiers).
   Parameters shadow everything, so the identifier rewriter must leave
   them alone: a param named `nType` must not become `XxxConst.NTYPE`
   just because some header defines NTYPE. */
static HB_BOOL hb_csInlineIsParam( const char * szParams, const char * szId )
{
   const char * q = szParams;
   HB_SIZE nIdLen;

   if( ! szParams || ! szId )
      return HB_FALSE;
   nIdLen = strlen( szId );
   while( *q )
   {
      const char * pStart;
      while( *q == ' ' || *q == ',' )
         q++;
      if( ! *q )
         break;
      pStart = q;
      while( *q && *q != ',' && *q != ' ' )
         q++;
      if( ( HB_SIZE ) ( q - pStart ) == nIdLen &&
          hb_strnicmp( pStart, szId, nIdLen ) == 0 )
         return HB_TRUE;
   }
   return HB_FALSE;
}

/* True if szId stands in the INLINE text as a word of its own — not a
   member after `:` or `::` — anywhere: a parameter, a codeblock
   parameter, a free variable. Case-insensitive, strings not skipped
   (a match there only keeps a `this.` that was not needed). */
static HB_BOOL hb_csInlineWordIsFree( const char * p, HB_SIZE nLen,
                                      const char * szId )
{
   HB_SIZE nIdLen = strlen( szId ), i = 0;

   while( i < nLen )
   {
      if( hb_csInlineIsIdCh( p[ i ] ) )
      {
         HB_SIZE nStart = i;
         while( i < nLen && hb_csInlineIsIdCh( p[ i ] ) )
            i++;
         if( i - nStart == nIdLen &&
             hb_strnicmp( p + nStart, szId, nIdLen ) == 0 &&
             ( nStart == 0 || p[ nStart - 1 ] != ':' ) )
            return HB_TRUE;
      }
      else
         i++;
   }
   return HB_FALSE;
}

/* The `[` at nAt in an INLINE body: 0 when it is not a subscript (it
   follows an operator, a comma or nothing, so it opens Harbour's
   [string] literal), 1 for a hash key, 2 for a numeric-keyed hash's key
   (HASHN, keyed by long), 3 for an array index. Decided as the AST
   emitter decides for HB_ET_ARRAYAT: a hash when the index is a string
   literal or a name whose type is STRING, or the receiver's name says
   hash; otherwise an array. *pnClose gets the position of the matching
   `]`. */
static int hb_csInlineSubscript( const char * p, HB_SIZE nLen, HB_SIZE nAt,
                                 HB_SIZE * pnClose )
{
   HB_SIZE k = nAt, nIdxStart, nIdxEnd, e;
   char    szName[ 128 ];
   int     iDepth = 0;
   HB_BOOL fInStr = HB_FALSE;
   char    cStrQ = '\0';

   while( k > 0 && ( p[ k - 1 ] == ' ' || p[ k - 1 ] == '\t' ) )
      k--;
   if( k == 0 || ! ( hb_csInlineIsIdCh( p[ k - 1 ] ) ||
                     p[ k - 1 ] == ']' || p[ k - 1 ] == ')' ) )
      return 0;

   for( e = nAt + 1; e < nLen; e++ )
   {
      if( fInStr )
      {
         if( p[ e ] == cStrQ )
            fInStr = HB_FALSE;
         continue;
      }
      if( p[ e ] == '"' || p[ e ] == '\'' )
      {
         fInStr = HB_TRUE;
         cStrQ = p[ e ];
      }
      else if( p[ e ] == '(' || p[ e ] == '[' || p[ e ] == '{' )
         iDepth++;
      else if( p[ e ] == ')' || p[ e ] == ']' || p[ e ] == '}' )
      {
         if( iDepth == 0 )
            break;
         iDepth--;
      }
   }
   if( e >= nLen || p[ e ] != ']' )
      return 0;
   *pnClose = e;

   nIdxStart = nAt + 1;
   while( nIdxStart < e && ( p[ nIdxStart ] == ' ' || p[ nIdxStart ] == '\t' ) )
      nIdxStart++;
   nIdxEnd = e;
   while( nIdxEnd > nIdxStart &&
          ( p[ nIdxEnd - 1 ] == ' ' || p[ nIdxEnd - 1 ] == '\t' ) )
      nIdxEnd--;
   if( nIdxStart < nIdxEnd && ( p[ nIdxStart ] == '"' || p[ nIdxStart ] == '\'' ) )
      return 1;
   /* a lone name as the index: its type */
   {
      HB_SIZE i = nIdxStart;
      while( i < nIdxEnd && hb_csInlineIsIdCh( p[ i ] ) )
         i++;
      if( i == nIdxEnd && i > nIdxStart && i - nIdxStart < sizeof( szName ) )
      {
         const char * szT;
         memcpy( szName, p + nIdxStart, i - nIdxStart );
         szName[ i - nIdxStart ] = '\0';
         szT = hb_astInferType( szName, NULL );
         if( szT && hb_stricmp( szT, "STRING" ) == 0 )
            return 1;
      }
   }
   /* the receiver's name */
   if( hb_csInlineIsIdCh( p[ k - 1 ] ) )
   {
      HB_SIZE nEnd = k, nStart = k;
      while( nStart > 0 && hb_csInlineIsIdCh( p[ nStart - 1 ] ) )
         nStart--;
      if( nEnd - nStart < sizeof( szName ) )
      {
         const char * szT;
         memcpy( szName, p + nStart, nEnd - nStart );
         szName[ nEnd - nStart ] = '\0';
         szT = hb_astInferType( szName, NULL );
         if( hb_astIsHashFamily( szT ) )
            return hb_astHashKeyKind( szT ) == 'N' ? 2 : 1;
      }
   }
   return 3;
}

static const char * hb_csTranslateInline( const char * szVal,
                                          const char * szParams )
{
   static char s_szBuf[ 1024 ];
   HB_SIZE      nIn, nOut = 0;
   HB_SIZE      nLen;
   const char * p;
   HB_BOOL      fInStr = HB_FALSE;
   char         cStrQ  = '\0';
   /* ( [ { nesting depth + active iif( rewrites (see the iif handler
      in the identifier branch below). */
   int          iDepth = 0;
   int          iIifTop = -1;
   struct { int depth; int commas; } aIif[ 16 ];
   /* open subscripts whose `]` needs a closing rewrite: `) - 1]` for an
      array index, `)]` for a numeric-keyed hash's */
   int          iSubTop = -1;
   struct { int depth; HB_BOOL fArray; } aSub[ 16 ];

   if( ! szVal )
      return szVal;

   /* Strip outer parens and surrounding whitespace */
   while( *szVal == ' ' || *szVal == '\t' )
      szVal++;
   nLen = strlen( szVal );
   while( nLen > 0 &&
          ( szVal[ nLen - 1 ] == ' ' || szVal[ nLen - 1 ] == '\t' ) )
      nLen--;

   /* Strip trailing `// ...` line comment — the PP can leave this in the
      raw INLINE text and it would otherwise collide with the `;` we
      append at the emit site. Only strip if it sits outside any string
      literal (a `//` inside `"..."` is data, not a comment). */
   {
      HB_SIZE i;
      HB_BOOL fInLit = HB_FALSE;   /* this pre-scan's own; the main scan starts afresh */
      char    cLitQ  = '\0';
      for( i = 0; i + 1 < nLen; i++ )
      {
         if( fInLit )
         {
            if( szVal[ i ] == cLitQ )
               fInLit = HB_FALSE;
            continue;
         }
         if( szVal[ i ] == '"' || szVal[ i ] == '\'' )
         {
            fInLit = HB_TRUE;
            cLitQ = szVal[ i ];
            continue;
         }
         if( szVal[ i ] == '/' && szVal[ i + 1 ] == '/' )
         {
            while( i > 0 && ( szVal[ i - 1 ] == ' ' || szVal[ i - 1 ] == '\t' ) )
               i--;
            nLen = i;
            break;
         }
      }
   }

   /* If the INLINE body contains `->` it's a workarea-ALIAS
      expression — unsupported in C#. Short-circuit the whole method
      body to a stub; otherwise our textual `::` / `:=` rewrites
      produce `(this.alias).->( ... )` which breaks C# syntax. This
      mirrors the hb_csWarnUnsupported treatment the regular emitter
      uses for HB_ET_ALIASEXPR. The method still exists so cross-file
      references compile; calling it at runtime no-ops.

      Scanned over [0,nLen) — i.e. after the trailing-comment strip
      above — so a `->` sitting in an INLINE line's `// ...` comment
      doesn't wrongly stub an otherwise valid method. */
   {
      HB_SIZE i;
      for( i = 0; i + 1 < nLen; i++ )
      {
         if( szVal[ i ] == '-' && szVal[ i + 1 ] == '>' )
            return hb_csRuntime( "MacroStub" );
      }
   }

   if( nLen >= 2 && szVal[ 0 ] == '(' && szVal[ nLen - 1 ] == ')' )
   {
      /* Only strip if these really are outer parens (balanced) */
      int    depth = 0;
      HB_SIZE i;
      HB_BOOL fOuter = HB_TRUE;
      for( i = 0; i < nLen; i++ )
      {
         if( szVal[ i ] == '(' )
            depth++;
         else if( szVal[ i ] == ')' )
         {
            depth--;
            if( depth == 0 && i + 1 < nLen )
            {
               fOuter = HB_FALSE;
               break;
            }
         }
      }
      if( fOuter )
      {
         szVal++;
         nLen -= 2;
      }
   }

   p = szVal;
   for( nIn = 0; nIn < nLen && nOut < sizeof( s_szBuf ) - 48; nIn++ )
   {
      /* String-literal contents are data — copy them through verbatim
         so no identifier rewrite (funcTab prefix or defines-map) fires
         inside `"..."` / `'...'`. Without this a literal like "result"
         gets mangled into "XxxConst.RESULT" when a define of that name
         exists (the map matches case-folded). */
      if( fInStr )
      {
         if( p[ nIn ] == cStrQ )
            fInStr = HB_FALSE;
         s_szBuf[ nOut++ ] = p[ nIn ];
         continue;
      }
      if( p[ nIn ] == '"' || p[ nIn ] == '\'' )
      {
         fInStr = HB_TRUE;
         cStrQ  = p[ nIn ];
         s_szBuf[ nOut++ ] = p[ nIn ];
         continue;
      }
      /* `{}` → `new List<dynamic>()`, Harbour's empty array (C# `{}` in
         expression context is a block).
         `{ => }` → empty hash, mirroring hb_csTranslateInit. Both
         forms allow interior whitespace; any other `{` falls through
         to the depth tracker at the bottom of the loop. */
      if( p[ nIn ] == '{' )
      {
         HB_SIZE k = nIn + 1;
         while( k < nLen && ( p[ k ] == ' ' || p[ k ] == '\t' ) )
            k++;
         if( k < nLen && p[ k ] == '}' )
         {
            memcpy( s_szBuf + nOut, "new List<dynamic>()", 19 );
            nOut += 19;
            nIn = k;
            continue;
         }
         if( k + 1 < nLen && p[ k ] == '=' && p[ k + 1 ] == '>' )
         {
            k += 2;
            while( k < nLen && ( p[ k ] == ' ' || p[ k ] == '\t' ) )
               k++;
            if( k < nLen && p[ k ] == '}' )
            {
               memcpy( s_szBuf + nOut, "new OrderedDictionary<dynamic, dynamic>()", 41 );
               nOut += 41;
               nIn = k;
               continue;
            }
         }
      }
      /* ::name → this.name, or Class.name for a CLASS VAR (static) —
         an instance reference to a static member is CS0176. Peek the
         identifier after `::` and check it against the current class. */
      if( p[ nIn ] == ':' && nIn + 1 < nLen && p[ nIn + 1 ] == ':' )
      {
         HB_SIZE nIdStart = nIn + 2;
         HB_SIZE nIdEnd   = nIdStart;
         char    szId[ 128 ];
         HB_BOOL fClassVar = HB_FALSE;
         HB_BOOL fDynMember = HB_FALSE;
         HB_BOOL fBare = HB_FALSE;
         while( nIdEnd < nLen && hb_csInlineIsIdCh( p[ nIdEnd ] ) )
            nIdEnd++;
         if( nIdEnd > nIdStart && ( nIdEnd - nIdStart ) < sizeof( szId ) )
         {
            memcpy( szId, p + nIdStart, nIdEnd - nIdStart );
            szId[ nIdEnd - nIdStart ] = '\0';
            fClassVar = hb_csIsClassVar( s_szCurrentClass, szId );
            if( ! fClassVar && s_fCurrentClassDynamic &&
                ! hb_csIsDeclaredMember( s_szCurrentClass, szId ) )
               fDynMember = HB_TRUE;
            /* written bare, as in a method body, when nothing in the
               INLINE text takes the name: `INLINE ::cName := cName` keeps
               its `this.` */
            fBare = ! fClassVar && ! fDynMember &&
                    hb_csIsDeclaredMember( s_szCurrentClass, szId ) &&
                    ! hb_csIsBuiltinObjMsg( szId ) &&
                    hb_stricmp( szId, "Super" ) != 0 &&
                    ! hb_csInlineIsParam( szParams, szId ) &&
                    ! hb_csInlineWordIsFree( p, nLen, szId ) &&
                    ! hb_csMemberNeedsThis( szId );
         }
         if( fClassVar && strlen( s_szCurrentClass ) < 32 )
         {
            HB_SIZE nC = strlen( s_szCurrentClass );
            memcpy( s_szBuf + nOut, s_szCurrentClass, nC );
            nOut += nC;
            s_szBuf[ nOut++ ] = '.';
         }
         else if( fDynMember )
         {
            /* undeclared member of a dynamic class → ((dynamic)this). */
            memcpy( s_szBuf + nOut, "((dynamic)this).", 16 );
            nOut += 16;
         }
         else if( ! fBare )
         {
            memcpy( s_szBuf + nOut, "this.", 5 );
            nOut += 5;
         }
         /* Consume the member identifier here, verbatim — otherwise
            the word loop below re-scans it as a free identifier and
            the funcTab / defines-map rewrites fire on a member name
            (`::nStatus` → `this.XConst.NSTATUS`). */
         if( nIdEnd > nIdStart )
         {
            HB_SIZE j;
            for( j = nIdStart; j < nIdEnd && nOut < sizeof( s_szBuf ) - 1; j++ )
               s_szBuf[ nOut++ ] = p[ j ];
            nIn = nIdEnd - 1;   /* outer ++ lands past the member */
         }
         else
            nIn++;   /* bare `::` with no identifier — skip second ':' */
         continue;
      }
      /* `obj:member` — a single-colon send: the dot. (`::` was handled
         above, `:=` is next; an identifier character decides.) */
      if( p[ nIn ] == ':' && nIn + 1 < nLen && hb_csInlineIsIdCh( p[ nIn + 1 ] ) )
      {
         s_szBuf[ nOut++ ] = '.';
         continue;
      }
      /* := → = (assignment, rewriting only when not followed by '=') */
      if( p[ nIn ] == ':' && nIn + 1 < nLen && p[ nIn + 1 ] == '=' )
      {
         s_szBuf[ nOut++ ] = '=';
         nIn++;
         continue;
      }
      /* <> → != (the PP canonicalizes a source-level != to <>) */
      if( p[ nIn ] == '<' && nIn + 1 < nLen && p[ nIn + 1 ] == '>' )
      {
         s_szBuf[ nOut++ ] = '!';
         s_szBuf[ nOut++ ] = '=';
         nIn++;
         continue;
      }
      /* .T. .t. .F. .f. — word-bounded logical literals */
      if( p[ nIn ] == '.' && nIn + 2 < nLen && p[ nIn + 2 ] == '.' &&
          ( p[ nIn + 1 ] == 'T' || p[ nIn + 1 ] == 't' ||
            p[ nIn + 1 ] == 'F' || p[ nIn + 1 ] == 'f' ) )
      {
         HB_BOOL fVal = ( p[ nIn + 1 ] == 'T' || p[ nIn + 1 ] == 't' );
         if( nIn == 0 || ! hb_csInlineIsIdCh( p[ nIn - 1 ] ) )
         {
            const char * szLit = fVal ? "true" : "false";
            HB_SIZE nL = fVal ? 4 : 5;
            memcpy( s_szBuf + nOut, szLit, nL );
            nOut += nL;
            nIn += 2;   /* skip T/F and trailing '.' */
            continue;
         }
      }
      /* .AND. / .OR. / .NOT. → && / || / ! (dot-delimited, any case).
         No clash with the .T./.F. handler above: that one only fires
         on a single T/t/F/f between the dots. */
      if( p[ nIn ] == '.' && ( nIn == 0 || ! hb_csInlineIsIdCh( p[ nIn - 1 ] ) ) )
      {
         if( nIn + 4 < nLen && p[ nIn + 4 ] == '.' &&
             hb_strnicmp( p + nIn + 1, "and", 3 ) == 0 )
         {
            memcpy( s_szBuf + nOut, "&&", 2 );
            nOut += 2;
            nIn += 4;
            continue;
         }
         if( nIn + 3 < nLen && p[ nIn + 3 ] == '.' &&
             hb_strnicmp( p + nIn + 1, "or", 2 ) == 0 )
         {
            memcpy( s_szBuf + nOut, "||", 2 );
            nOut += 2;
            nIn += 3;
            continue;
         }
         if( nIn + 4 < nLen && p[ nIn + 4 ] == '.' &&
             hb_strnicmp( p + nIn + 1, "not", 3 ) == 0 )
         {
            s_szBuf[ nOut++ ] = '!';
            nIn += 4;
            continue;
         }
      }
      /* self / Self (word-bounded) → this */
      if( ( p[ nIn ] == 's' || p[ nIn ] == 'S' ) && nIn + 3 < nLen &&
          ( p[ nIn + 1 ] == 'e' || p[ nIn + 1 ] == 'E' ) &&
          ( p[ nIn + 2 ] == 'l' || p[ nIn + 2 ] == 'L' ) &&
          ( p[ nIn + 3 ] == 'f' || p[ nIn + 3 ] == 'F' ) &&
          ( nIn + 4 == nLen || ! hb_csInlineIsIdCh( p[ nIn + 4 ] ) ) &&
          ( nIn == 0 || ! hb_csInlineIsIdCh( p[ nIn - 1 ] ) ) )
      {
         memcpy( s_szBuf + nOut, "this", 4 );
         nOut += 4;
         nIn += 3;   /* skip "elf", outer ++ skips 's' */
         continue;
      }
      /* Identifier token: look up in hbfuncs.tab. If it's a Harbour
         built-in with a namespace prefix, emit `Prefix.UPPERCASE` so
         the call resolves at C# compile time. Mirrors hb_csFuncMap's
         treatment of HB_ET_FUNCALL — needed here because class VAR
         INIT values and INLINE bodies come through as raw text, not
         AST, so the normal emitter path doesn't touch them. */
      if( ( ( p[ nIn ] >= 'A' && p[ nIn ] <= 'Z' ) ||
            ( p[ nIn ] >= 'a' && p[ nIn ] <= 'z' ) ||
            p[ nIn ] == '_' ) &&
          ( nIn == 0 || ! hb_csInlineIsIdCh( p[ nIn - 1 ] ) ) )
      {
         HB_SIZE nIdStart = nIn;
         HB_SIZE nIdLen;
         char    szId[ 128 ];
         const char * szPrefix;
         while( nIn < nLen && hb_csInlineIsIdCh( p[ nIn ] ) )
            nIn++;
         nIdLen = nIn - nIdStart;
         if( nIdLen < sizeof( szId ) )
         {
            memcpy( szId, p + nIdStart, nIdLen );
            szId[ nIdLen ] = '\0';
            /* NIL → null. Reserved word, so no param/member can shadow
               it and the scope checks below don't apply. */
            if( nIdLen == 3 && hb_strnicmp( szId, "nil", 3 ) == 0 )
            {
               memcpy( s_szBuf + nOut, "null", 4 );
               nOut += 4;
               nIn--;   /* outer loop `nIn++` advances past last id char */
               continue;
            }
            /* iif( a, b, c ) → (( a ) ? ( b ) : ( c )) — streaming:
               emit `((` now, then rewrite this call's two depth-0
               commas to `) ? (` / `) : (` and its closing paren to
               `))` as the main loop reaches them (aIif stack + the
               depth tracker at the bottom of the loop). Must stay a
               real ternary: an eager HbRuntime.IIF() helper would
               evaluate the losing branch, breaking the common
               `iif(hb_HHasKey(h, k), h[k], default)` guard idiom. */
            if( nIdLen == 3 && hb_strnicmp( szId, "iif", 3 ) == 0 )
            {
               HB_SIZE k = nIn;
               while( k < nLen && ( p[ k ] == ' ' || p[ k ] == '\t' ) )
                  k++;
               if( k < nLen && p[ k ] == '(' &&
                   iIifTop < ( int ) HB_SIZEOFARRAY( aIif ) - 1 )
               {
                  memcpy( s_szBuf + nOut, "((", 2 );
                  nOut += 2;
                  iDepth++;
                  iIifTop++;
                  aIif[ iIifTop ].depth = iDepth;
                  aIif[ iIifTop ].commas = 0;
                  nIn = k;   /* outer ++ lands past the '(' */
                  continue;
               }
            }
            /* Two scopes outrank any global rewrite:
               - a member name after a single-colon send (`oObj:Panel`)
                 belongs to the receiver, not the defines-map / funcTab;
               - an INLINE method parameter shadows everything. */
            if( ( nIdStart > 0 && p[ nIdStart - 1 ] == ':' ) ||
                hb_csInlineIsParam( szParams, szId ) )
            {
               HB_SIZE j;
               for( j = 0; j < nIdLen && nOut < sizeof( s_szBuf ) - 1; j++ )
                  s_szBuf[ nOut++ ] = szId[ j ];
               nIn--;   /* outer loop `nIn++` advances past last id char */
               continue;
            }
            szPrefix = hb_csFuncTabPrefix( szId );
            if( szPrefix )
            {
               const char * szCanon = hb_funcTabCanonName( szId );
               const char * szCall;
               HB_SIZE j;
               if( ! szCanon ) szCanon = szId;
               szCall = strcmp( szPrefix, "HbRuntime" ) == 0 ? hb_csRuntime( szCanon ) : NULL;
               if( szCall )
                  for( j = 0; szCall[ j ] && nOut < sizeof( s_szBuf ) - 1; j++ )
                     s_szBuf[ nOut++ ] = szCall[ j ];
               else
               {
                  for( j = 0; szPrefix[ j ] && nOut < sizeof( s_szBuf ) - 1; j++ )
                     s_szBuf[ nOut++ ] = szPrefix[ j ];
                  if( nOut < sizeof( s_szBuf ) - 1 )
                     s_szBuf[ nOut++ ] = '.';
                  for( j = 0; szCanon[ j ] && nOut < sizeof( s_szBuf ) - 1; j++ )
                     s_szBuf[ nOut++ ] = szCanon[ j ];
               }
            }
            else
            {
               /* Header `#define` from the defines-map gets the same
                  qualified-name treatment as a Harbour built-in: a bare
                  PANELSIGNON in a CLASS VAR INIT or INLINE body becomes
                  `PanelsConst.PANELSIGNON`. Without this, the inline
                  translator emits PANELSIGNON unqualified — CS0103 at
                  C# compile because the per-source Const class isn't in
                  the file's `using static` set. Mirrors HB_ET_VARIABLE's
                  hb_defineMapLookup branch in hb_csEmitExpr. */
               const char * szDefCanon = NULL;
               const char * szDefClass =
                  hb_defineMapLookupCanon( szId, &szDefCanon );
               if( szDefClass && szDefCanon )
               {
                  HB_SIZE j;
                  for( j = 0; szDefClass[ j ] && nOut < sizeof( s_szBuf ) - 1; j++ )
                     s_szBuf[ nOut++ ] = szDefClass[ j ];
                  if( nOut < sizeof( s_szBuf ) - 1 )
                     s_szBuf[ nOut++ ] = '.';
                  for( j = 0; szDefCanon[ j ] && nOut < sizeof( s_szBuf ) - 1; j++ )
                     s_szBuf[ nOut++ ] = szDefCanon[ j ];
               }
               else
               {
                  HB_SIZE j;
                  for( j = 0; j < nIdLen && nOut < sizeof( s_szBuf ) - 1; j++ )
                     s_szBuf[ nOut++ ] = szId[ j ];
               }
            }
         }
         nIn--;   /* outer loop `nIn++` advances past last id char */
         continue;
      }
      /* `recv[ idx ]`: rebased as the AST emitter rebases a subscript
         (HB_ET_ARRAYAT). An array's 1-based index goes through I(),
         an integer literal with its source value; a hash's key passes
         as it is, a numeric-keyed hash's cast to long. The `]` that
         closes it is rewritten through aSub. */
      if( p[ nIn ] == '[' )
      {
         HB_SIZE nClose = 0;
         int     iKind = hb_csInlineSubscript( p, nLen, nIn, &nClose );
         if( iKind == 3 )
         {
            HB_SIZE i = nIn + 1, nD;
            while( i < nClose && ( p[ i ] == ' ' || p[ i ] == '\t' ) )
               i++;
            nD = i;
            while( nD < nClose && p[ nD ] >= '0' && p[ nD ] <= '9' )
               nD++;
            if( nD > i && nD - i < 18 )
            {
               HB_SIZE j = nD;
               while( j < nClose && ( p[ j ] == ' ' || p[ j ] == '\t' ) )
                  j++;
               if( j == nClose )
               {
                  char szNum[ 24 ];
                  memcpy( szNum, p + i, nD - i );
                  szNum[ nD - i ] = '\0';
                  nOut += hb_snprintf( s_szBuf + nOut, sizeof( s_szBuf ) - nOut,
                                       "[%s(%" HB_PF64 "d)]", hb_csRuntime( "I" ),
                                       ( HB_I64 ) atoll( szNum ) );
                  nIn = nClose;
                  continue;
               }
            }
         }
         if( ( iKind == 3 || iKind == 2 ) &&
             iSubTop < ( int ) HB_SIZEOFARRAY( aSub ) - 1 )
         {
            char szOpenI[ 32 ];
            const char * szOpen = "[(long)(";
            if( iKind == 3 )
            {
               hb_snprintf( szOpenI, sizeof( szOpenI ), "[%s(", hb_csRuntime( "I" ) );
               szOpen = szOpenI;
            }
            HB_SIZE nL = strlen( szOpen );
            memcpy( s_szBuf + nOut, szOpen, nL );
            nOut += nL;
            iDepth++;
            iSubTop++;
            aSub[ iSubTop ].depth = iDepth;
            aSub[ iSubTop ].fArray = iKind == 3;
            continue;
         }
      }
      if( p[ nIn ] == ']' && iSubTop >= 0 && iDepth == aSub[ iSubTop ].depth )
      {
         const char * szClose = ")]";   /* I( … ) and (long)( … ) alike */
         HB_SIZE nL = strlen( szClose );
         memcpy( s_szBuf + nOut, szClose, nL );
         nOut += nL;
         iSubTop--;
         iDepth--;
         continue;
      }
      /* Depth-aware fall-through: track ( [ { nesting so an active
         iif( rewrite (aIif stack above) can recognize its own
         top-level commas and closing paren. Commas nested deeper —
         inside a call, subscript, or array literal argument — copy
         through untouched. */
      if( p[ nIn ] == '(' || p[ nIn ] == '[' || p[ nIn ] == '{' )
         iDepth++;
      else if( p[ nIn ] == ')' || p[ nIn ] == ']' || p[ nIn ] == '}' )
      {
         if( iIifTop >= 0 && p[ nIn ] == ')' &&
             iDepth == aIif[ iIifTop ].depth )
         {
            memcpy( s_szBuf + nOut, "))", 2 );
            nOut += 2;
            iIifTop--;
            iDepth--;
            continue;
         }
         iDepth--;
      }
      else if( p[ nIn ] == ',' && iIifTop >= 0 &&
               iDepth == aIif[ iIifTop ].depth &&
               aIif[ iIifTop ].commas < 2 )
      {
         memcpy( s_szBuf + nOut,
                 aIif[ iIifTop ].commas == 0 ? ") ? (" : ") : (", 5 );
         nOut += 5;
         aIif[ iIifTop ].commas++;
         continue;
      }
      s_szBuf[ nOut++ ] = p[ nIn ];
   }
   s_szBuf[ nOut ] = '\0';
   return s_szBuf;
}

/* True if szVal has a comma at paren-depth 0 (outside any nested call
   or subexpression). Determines whether an INLINE body is a single
   expression (`=> expr`) or a sequence of statements (block body). */
static HB_BOOL hb_csInlineHasTopLevelComma( const char * szVal )
{
   int depth = 0;
   HB_BOOL fInStr = HB_FALSE;
   char cStrQ = '\0';

   if( ! szVal )
      return HB_FALSE;
   while( *szVal )
   {
      char c = *szVal++;
      if( fInStr )
      {
         if( c == cStrQ )
            fInStr = HB_FALSE;
         continue;
      }
      if( c == '"' || c == '\'' )
      {
         fInStr = HB_TRUE;
         cStrQ = c;
         continue;
      }
      if( c == '(' || c == '[' || c == '{' )
         depth++;
      else if( c == ')' || c == ']' || c == '}' )
         depth--;
      else if( c == ',' && depth == 0 )
         return HB_TRUE;
   }
   return HB_FALSE;
}

/* Trim leading and trailing blanks in place. */
static void hb_csTrimBoth( char * sz )
{
   char *  p = sz;
   HB_SIZE n;

   while( *p == ' ' || *p == '\t' )
      p++;
   if( p != sz )
      memmove( sz, p, strlen( p ) + 1 );
   n = strlen( sz );
   while( n > 0 && ( sz[ n - 1 ] == ' ' || sz[ n - 1 ] == '\t' ) )
      sz[ --n ] = '\0';
}

static const char * hb_csTranslateInit( const char * szVal )
{
   static char s_szBuf[ 512 ];
   HB_SIZE nLen;

   if( ! szVal )
      return szVal;


   nLen = strlen( szVal );

   /* Strip trailing line comment (two-slash to end-of-string). The
      preprocessor preserves the comment in the raw INIT text, which
      would otherwise eat the terminating semicolon we append at the
      emit site, and also prevents .F. / .T. / NIL / READONLY from
      matching the canonical checks below. Block comments are left
      alone — they do not span EOL. */
   {
      HB_SIZE i;
      for( i = 0; i + 1 < nLen; i++ )
      {
         if( szVal[ i ] == '/' && szVal[ i + 1 ] == '/' )
         {
            while( i > 0 && ( szVal[ i - 1 ] == ' ' || szVal[ i - 1 ] == '\t' ) )
               i--;
            if( i < sizeof( s_szBuf ) )
            {
               memcpy( s_szBuf, szVal, i );
               s_szBuf[ i ] = '\0';
               szVal = s_szBuf;
               nLen = i;
            }
            break;
         }
      }
   }

   /* Strip trailing READONLY */
   if( nLen > 9 && hb_stricmp( szVal + nLen - 8, "READONLY" ) == 0 )
   {
      nLen -= 8;
      while( nLen > 0 && szVal[ nLen - 1 ] == ' ' )
         nLen--;
      if( nLen < sizeof( s_szBuf ) )
      {
         memcpy( s_szBuf, szVal, nLen );
         s_szBuf[ nLen ] = '\0';
         szVal = s_szBuf;
      }
   }

   /* .T. / .F. → true / false */
   if( hb_stricmp( szVal, ".T." ) == 0 )
      return "true";
   if( hb_stricmp( szVal, ".F." ) == 0 )
      return "false";

   /* NIL → null */
   if( hb_stricmp( szVal, "NIL" ) == 0 )
      return "null";

   /* {} → empty array (fully qualified — see comment in the char-scan
      branch above for why System.Array is needed). */
   if( strcmp( szVal, "{}" ) == 0 )
      return "new List<dynamic>()";

   /* { => } → empty hash. Match with any whitespace between tokens. */
   {
      const char * p = szVal;
      if( *p == '{' )
      {
         p++;
         while( *p == ' ' || *p == '\t' ) p++;
         if( *p == '=' && p[ 1 ] == '>' )
         {
            p += 2;
            while( *p == ' ' || *p == '\t' ) p++;
            if( *p == '}' && p[ 1 ] == '\0' )
               return "new OrderedDictionary<string, dynamic>()";
         }
      }
   }

   /* Numeric literal with decimal point → append m suffix */
   if( strchr( szVal, '.' ) && szVal[ 0 ] != '.' &&
       ( ( szVal[ 0 ] >= '0' && szVal[ 0 ] <= '9' ) || szVal[ 0 ] == '-' || szVal[ 0 ] == '+' ) )
   {
      nLen = strlen( szVal );
      if( nLen < sizeof( s_szBuf ) - 1 )
      {
         memcpy( s_szBuf, szVal, nLen );
         s_szBuf[ nLen ] = 'm';
         s_szBuf[ nLen + 1 ] = '\0';
         return s_szBuf;
      }
   }

   /* `{ |a, b| expr }` — a codeblock initialiser. The INLINE
      translator below has no notion of codeblock syntax and passes the
      braces through verbatim, emitting `{ || true }` into C# (CS1525
      invalid expression term). Lower it to the same shape the AST
      emitter produces for HB_ET_CODEBLOCK: an explicit Func<> cast,
      needed because C# cannot infer a delegate type for a lambda
      assigned to a `dynamic` field. Arity comes from the parameter
      list, and the body goes through the INLINE translator with those
      parameters declared so they are not mistaken for functions. */
   {
      const char * p = szVal;

      while( *p == ' ' || *p == '\t' )
         p++;
      if( *p == '{' )
      {
         const char * pBar = NULL;
         p++;
         while( *p == ' ' || *p == '\t' )
            p++;
         if( *p == '|' )
            pBar = strchr( p + 1, '|' );
         if( pBar )
         {
            const char * pClose = strrchr( pBar, '}' );

            if( pClose && pClose > pBar )
            {
               static char s_szCB[ 1024 ];
               char szParams[ 256 ], szBody[ 512 ];
               HB_SIZE nP = ( HB_SIZE ) ( pBar - ( p + 1 ) );
               HB_SIZE nB = ( HB_SIZE ) ( pClose - ( pBar + 1 ) );

               if( nP < sizeof( szParams ) && nB < sizeof( szBody ) )
               {
                  int iCount = 0, iOff = 0, j;
                  char szFunc[ 160 ];
                  const char * q;

                  memcpy( szParams, p + 1, nP );
                  szParams[ nP ] = '\0';
                  memcpy( szBody, pBar + 1, nB );
                  szBody[ nB ] = '\0';
                  hb_csTrimBoth( szParams );
                  hb_csTrimBoth( szBody );

                  if( *szParams )
                  {
                     iCount = 1;
                     for( q = szParams; *q; q++ )
                        if( *q == ',' )
                           iCount++;
                  }

                  szFunc[ 0 ] = '\0';
                  for( j = 0; j <= iCount &&
                       iOff < ( int ) sizeof( szFunc ) - 12; j++ )
                     iOff += hb_snprintf( szFunc + iOff,
                                          sizeof( szFunc ) - iOff,
                                          "dynamic%s", j < iCount ? ", " : "" );

                  hb_snprintf( s_szCB, sizeof( s_szCB ),
                               "((Func<%s>)((%s) => %s))", szFunc, szParams,
                               hb_csTranslateInline( szBody, szParams ) );
                  return s_szCB;
               }
            }
         }
      }
   }

   /* Fall through to the INLINE translator for general expressions:
      handles identifier remapping via hbfuncs.tab so `SPACE(30)` →
      `Space(30)` and `ctod("")` → `CToD("")`, HbRuntime's spelling.
      No parameter list — CLASS VAR INIT values have no params. */
   return hb_csTranslateInline( szVal, NULL );
}

/* ---- Helpers ---- */

static void hb_csEmitBlankLines( FILE * yyc, int iLine )
{
   if( iLine > 0 && s_iLastLine > 0 && iLine > s_iLastLine + 1 )
      fprintf( yyc, "\n" );
   if( iLine > 0 )
      s_iLastLine = iLine;
}

static void hb_csEmitIndent( FILE * yyc, int iIndent )
{
   int i;
   s_iLineIndent = iIndent;
   for( i = 0; i < iIndent; i++ )
      fprintf( yyc, "    " );
}

/* C# operator string */
static const char * hb_csOperatorStr( HB_EXPRTYPE type )
{
   switch( type )
   {
      case HB_EO_PLUS:    return " + ";
      case HB_EO_MINUS:   return " - ";
      case HB_EO_MULT:    return " * ";
      case HB_EO_DIV:     return " / ";
      case HB_EO_MOD:     return " % ";
      case HB_EO_ASSIGN:  return " = ";
      case HB_EO_PLUSEQ:  return " += ";
      case HB_EO_MINUSEQ: return " -= ";
      case HB_EO_MULTEQ:  return " *= ";
      case HB_EO_DIVEQ:   return " /= ";
      case HB_EO_MODEQ:   return " %= ";
      case HB_EO_EXPEQ:   return " ^= ";  /* TODO: a = HbRuntime.Pow(a, b) — C# ^= is XOR */
      case HB_EO_EQUAL:   return " == ";
      case HB_EO_EQ:      return " == ";
      case HB_EO_NE:      return " != ";
      case HB_EO_LT:      return " < ";
      case HB_EO_GT:      return " > ";
      case HB_EO_LE:      return " <= ";
      case HB_EO_GE:      return " >= ";
      case HB_EO_AND:     return " && ";
      case HB_EO_OR:      return " || ";
      default:            return " ??? ";
   }
}

/* The C# class a contrib library's functions live in: the library's
   directory name with its first letter upper-cased, and the letter after
   a leading "hb" too — hbwin -> HbWin, hbsqlit3 -> HbSqlit3, xhb -> Xhb.
   Each library is its own project under src/transpiler/libraries/<lib>/
   declaring `public static class <that name>`. */
static const char * hb_csLibraryClass( const char * szLib, char * szBuf, HB_SIZE nBuf )
{
   HB_SIZE n = strlen( szLib );

   if( n >= nBuf )
      n = nBuf - 1;
   memcpy( szBuf, szLib, n );
   szBuf[ n ] = '\0';
   if( n > 0 )
      szBuf[ 0 ] = ( char ) HB_TOUPPER( ( HB_UCHAR ) szBuf[ 0 ] );
   if( n > 2 && hb_strnicmp( szLib, "hb", 2 ) == 0 )
      szBuf[ 2 ] = ( char ) HB_TOUPPER( ( HB_UCHAR ) szBuf[ 2 ] );
   return szBuf;
}

/* Map a function name to its HbRuntime form, e.g. str → HbRuntime.Str.
   The prefix and the canonical spelling both come from hbfuncs.tab
   (include/hbfunctab.h): Harbour ignores case and real code writes
   `INT()`, `int()` and `Int()`, while C# needs the one spelling HbRuntime
   declares (and `int` alone is a C# keyword). A name with no prefix (the
   program's own functions) is returned unchanged, in its source spelling. */
static const char * hb_csFuncMap( const char * szName )
{
   static char s_szBuf[ 128 ];
   const char * szPrefix;

   /* ToString() collides with object.ToString() inherited by every
      emitted class, so a bare `ToString(x)` call resolves to the
      zero-arg instance method and fails with CS1501. Qualify to
      avoid the shadow:
        - if a user PROCEDURE/FUNCTION ToString is declared in the
          corpus (reftab will have the entry), emit `Program.ToString`
          so the user's implementation wins. Program's static import
          isn't enough because the instance method takes precedence;
          the explicit `Program.` qualifier sidesteps that.
        - otherwise fall back to a thin HbRuntime.ToString stub
          (delegates to Str) so the number-to-string idiom used by
          easipos authors coming from C# keeps compiling even in
          trees that don't ship a ToString.prg.
      Method-call sites (`obj:ToString()`) go through HB_ET_SEND,
      not this path, so a genuine class method is unaffected. */
   if( hb_stricmp( szName, "ToString" ) == 0 )
   {
      if( s_pRefTab && hb_refTabParamCount( s_pRefTab, "ToString" ) >= 0 )
         return "Program.ToString";
      return "HbRuntime.ToString";
   }

   szPrefix = hb_csFuncTabPrefix( szName );
   if( szPrefix )
   {
      /* Use the canonical name recorded in hbfuncs.tab — that matches
         the actual method HbRuntime declares (C# is case-
         sensitive; Harbour is not, so the source-site spelling is
         unreliable). Fall back to the source name if for some reason
         the canonical isn't there. */
      const char * szCanon = hb_funcTabCanonName( szName );
      if( ! szCanon ) szCanon = szName;
      if( strcmp( szPrefix, "HbRuntime" ) == 0 )
         hb_snprintf( s_szBuf, sizeof( s_szBuf ), "%s", hb_csRuntime( szCanon ) );
      else
         hb_snprintf( s_szBuf, sizeof( s_szBuf ), "%s.%s", szPrefix, szCanon );
      return s_szBuf;
   }
   return szName;
}

/* Check if a name matches a known class. We check two sources:
     1. s_pClassList — classes defined in the file currently being
        emitted (the local AST class list)
     2. s_pRefTab    — classes recorded by the cross-file scan
                       (-GF), so ClassName():New() patterns work even
                       when ClassName is defined in another file */
static HB_BOOL hb_csIsClassName( const char * szName )
{
   PHB_AST_NODE pStmt = s_pClassList;
   while( pStmt )
   {
      if( pStmt->type == HB_AST_CLASS &&
          hb_stricmp( pStmt->value.asClass.szName, szName ) == 0 )
         return HB_TRUE;
      pStmt = pStmt->pNext;
   }
   if( hb_refTabIsClass( s_pRefTab, szName ) )
      return HB_TRUE;
   return HB_FALSE;
}

/* Check if expression is the ClassName():New() constructor pattern.
   Returns the class name if matched, NULL otherwise. */
/* Check if expression is a ClassName():Method() constructor pattern.
   Returns the class name if the object part is a FUNCALL to a known class, NULL otherwise. */
static const char * hb_csIsConstructor( PHB_EXPR pExpr )
{
   const char * szClassName;

   if( pExpr->ExprType != HB_ET_SEND )
      return NULL;

   /* Must have a message (method name) */
   if( ! pExpr->value.asMessage.szMessage )
      return NULL;

   /* Object must be a FUNCALL to a known class name */
   if( ! pExpr->value.asMessage.pObject ||
       pExpr->value.asMessage.pObject->ExprType != HB_ET_FUNCALL )
      return NULL;

   {
      PHB_EXPR pCall = pExpr->value.asMessage.pObject;
      if( ! pCall->value.asFunCall.pFunName ||
          pCall->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME )
         return NULL;

      szClassName = pCall->value.asFunCall.pFunName->value.asSymbol.name;
      if( hb_csIsClassName( szClassName ) )
         return szClassName;
   }

   return NULL;
}

/* Whether `Class():New()` / `:Init()` names a method with a body to
   run. For a class declared in THIS unit the AST decides — the reftab
   is shared across units and may hold another unit's class of the same
   name; once the INHERIT chain leaves the unit, or for a class declared
   elsewhere, the reftab's chain answers. */
static HB_BOOL hb_csCtorDeclares( const char * szClass, const char * szMethod )
{
   const char * szC = szClass;
   int iGuard = 0;
   while( szC && *szC && iGuard++ < 64 )
   {
      PHB_AST_NODE pStmt;
      PHB_AST_NODE pFound = NULL;
      for( pStmt = s_pClassList; pStmt; pStmt = pStmt->pNext )
         if( pStmt->type == HB_AST_CLASS && pStmt->value.asClass.szName &&
             hb_stricmp( pStmt->value.asClass.szName, szC ) == 0 )
         {
            pFound = pStmt;
            break;
         }
      if( ! pFound )
      {
         char szKey[ 256 ];
         return hb_csClassMethodKey( szC, szMethod, szKey, sizeof( szKey ) ) != NULL;
      }
      for( pStmt = pFound->value.asClass.pMembers; pStmt; pStmt = pStmt->pNext )
         if( pStmt->type == HB_AST_CLASSMETHOD &&
             pStmt->value.asClassMethod.szName &&
             hb_stricmp( pStmt->value.asClassMethod.szName, szMethod ) == 0 )
            return HB_TRUE;
      szC = pFound->value.asClass.szParent;
   }
   return HB_FALSE;
}

/* Does the send carry a real (non-omitted) first argument? */
static HB_BOOL hb_csSendHasArgs( PHB_EXPR pExpr )
{
   PHB_EXPR pArgs = pExpr ? pExpr->value.asMessage.pParms : NULL;
   if( ! pArgs )
      return HB_FALSE;
   if( pArgs->ExprType == HB_ET_ARGLIST || pArgs->ExprType == HB_ET_LIST )
      return pArgs->value.asList.pExprList &&
             pArgs->value.asList.pExprList->ExprType != HB_ET_NONE;
   return pArgs->ExprType != HB_ET_NONE;
}

/* Whether `X():M( … )`, emitted `new X().M( … )`, needs a `(X)` cast. It
   does not when the row the call resolves to is X's own and answers X: a
   method whose RETURNs are all Self is its class (test117). An inherited
   M answers its declaring class, any other result is dynamic, and both
   keep the cast. */
static HB_BOOL hb_csCtorResultNeedsCast( const char * szCtor, const char * szMsg )
{
   char szKey[ 256 ], szOwn[ 256 ];
   const char * szRow = hb_csClassMethodKey( szCtor, szMsg, szKey, sizeof( szKey ) );
   const char * szRet;
   if( ! szRow || ! s_pRefTab )
      return HB_TRUE;
   hb_snprintf( szOwn, sizeof( szOwn ), "%s::%s__%s", szCtor, szCtor, szMsg );
   if( hb_stricmp( szRow, szOwn ) != 0 )
      return HB_TRUE;
   szRet = hb_refTabReturnType( s_pRefTab, szRow );
   return ! szRet || hb_stricmp( szRet, szCtor ) != 0;
}

/* The message a class function's new instance is sent, as its C# method:
   the first letter upper-cased. Harbour names are case-insensitive and
   some source writes `:new( … )`, which would be C#'s keyword `new`. */
static const char * hb_csCtorMsgName( const char * szMsg, char * szBuf, HB_SIZE nSize )
{
   HB_SIZE nLen = strlen( szMsg );
   if( nLen == 0 || nLen >= nSize )
      return szMsg;
   szBuf[ 0 ] = ( szMsg[ 0 ] >= 'a' && szMsg[ 0 ] <= 'z' ) ? szMsg[ 0 ] - 'a' + 'A' : szMsg[ 0 ];
   memcpy( szBuf + 1, szMsg + 1, nLen );
   return szBuf;
}

/* Does the emission of this constructor call carry a `(Class)` cast, or
   HbRuntime.Initialised() for a class with only an Init, so that as a
   receiver it must be parenthesised? */
static HB_BOOL hb_csCtorEmitsCast( PHB_EXPR pExpr, const char * szCtor )
{
   const char * szMsg = pExpr->value.asMessage.szMessage;
   /* any message but New is a send to the new instance, with or without
      arguments (`X():Init()`) */
   if( szMsg && ( hb_csSendHasArgs( pExpr ) || hb_stricmp( szMsg, "New" ) != 0 ) )
   {
      if( hb_stricmp( szMsg, "New" ) == 0 && ! hb_csCtorDeclares( szCtor, "New" ) &&
          hb_csCtorDeclares( szCtor, "Init" ) )
         return HB_TRUE;
      return hb_csCtorResultNeedsCast( szCtor, szMsg );
   }
   if( hb_csCtorDeclares( szCtor, "New" ) )
      return hb_csCtorResultNeedsCast( szCtor, "New" );
   return hb_csCtorDeclares( szCtor, "Init" );
}

/* `dDate++` / `--dDate` is date arithmetic in Harbour; C# DateOnly and
   DateTime have no ++. For an operand the emitter knows as a DATE or
   TIMESTAMP variable, emit `d = d.AddDays( +-1 )` and report it handled
   (the pre / post distinction only matters in expression position,
   where the corpus never puts a date step). */
static HB_BOOL hb_csEmitDateStep( PHB_EXPR pLeft, int iDelta, FILE * yyc )
{
   const char * szT;
   if( ! pLeft || pLeft->ExprType != HB_ET_VARIABLE )
      return HB_FALSE;
   szT = hb_csArgVarType( pLeft->value.asSymbol.name );
   if( ! szT || ( hb_stricmp( szT, "DATE" ) != 0 &&
                  hb_stricmp( szT, "TIMESTAMP" ) != 0 ) )
      return HB_FALSE;
   hb_csEmitExpr( pLeft, yyc, HB_FALSE );
   fprintf( yyc, " = " );
   hb_csEmitExpr( pLeft, yyc, HB_TRUE );
   fprintf( yyc, ".AddDays(%d)", iDelta );
   return HB_TRUE;
}

/* ---- Emit-side static type of an expression ----

   By emission time the walker's inference has been folded into what
   each variable was declared as (hb_csArgVarType), the reftab's return
   and member types, the fieldtypes map and hbfuncs.tab. This probe
   reads those back as the C# type the operand will have in the emitted
   code — "DateOnly", "string", "decimal", "long", "bool", a class name
   — or NULL when the operand is dynamic or unresolvable. Two rewrites
   need it, both forced by C# rather than Harbour: DateOnly has no
   arithmetic operators and string has no ordering operators (CS0019).
   When the probe says NULL the operator emits as before, which for a
   dynamic operand is what the DLR wants. */
static const char * hb_csKnownCsType( const char * szHbType )
{
   const char * szCs;
   if( ! szHbType || strcmp( szHbType, "-" ) == 0 )
      return NULL;
   szCs = hb_csTypeMap( szHbType );
   if( ! szCs || strcmp( szCs, "dynamic" ) == 0 ||
       strcmp( szCs, "object" ) == 0 )
      return NULL;
   return szCs;
}

static HB_BOOL hb_csCsTypeIsNumber( const char * szCs )
{
   return szCs && ( strcmp( szCs, "decimal" ) == 0 ||
                    strcmp( szCs, "long" ) == 0 );
}

static HB_BOOL hb_csCsTypeIs( const char * szCs, const char * szWant )
{
   return szCs && strcmp( szCs, szWant ) == 0;
}

/* The declared type of a DATA member of the class being emitted, NULL
   when the member is untyped or not a DATA member of this class. */
static const char * hb_csMemberHbType( const char * szMember )
{
   PHB_AST_NODE pStmt;

   if( ! s_szCurrentClass[ 0 ] || ! szMember )
      return NULL;
   for( pStmt = s_pClassList; pStmt; pStmt = pStmt->pNext )
   {
      if( pStmt->type == HB_AST_CLASS && pStmt->value.asClass.szName &&
          hb_stricmp( pStmt->value.asClass.szName, s_szCurrentClass ) == 0 )
      {
         PHB_AST_NODE pMember;
         for( pMember = pStmt->value.asClass.pMembers; pMember;
              pMember = pMember->pNext )
            if( pMember->type == HB_AST_CLASSDATA &&
                pMember->value.asClassData.szName &&
                hb_stricmp( pMember->value.asClassData.szName,
                            szMember ) == 0 )
            {
               /* `VAR o AS CLASS X` in X's own spelling */
               if( pMember->value.asClassData.szType )
                  return hb_astDeclCanon( s_pRefTab,
                                          pMember->value.asClassData.szType );
               /* an undeclared `VAR oX` with no INIT is declared as the
                  class its name names (hb_astInferTypeFromInit's name
                  rule, oTestOrmTable a TestOrmTable): read it the same,
                  so a send through it resolves */
               if( pMember->value.asClassData.iKind != HB_AST_DATA_ACCESS &&
                   pMember->value.asClassData.iKind != HB_AST_DATA_ASSIGN &&
                   ( ! pMember->value.asClassData.szInit ||
                     ! pMember->value.asClassData.szInit[ 0 ] ) )
                  return hb_astObjectNameClass( s_pRefTab, szMember );
               return NULL;
            }
         return NULL;
      }
   }
   return NULL;
}

static const char * hb_csExprCsType( PHB_EXPR pExpr );

/* C# type of `recv:member` / `recv:method( ... )`: a DATA member of
   the class being emitted by its declaration, a def-class field by
   the fieldtypes map, anything else by the reftab row found up the
   receiver class's INHERIT chain (`Class::member` first, then the
   method form — hb_csClassMethodKey). The receiver class is whatever
   the probe resolves the receiver expression to: a typed local or
   parameter, a member of a typed receiver, a function returning the
   class, or the class constructor itself. */
/* The same in Harbour's type names: what keeps an ARRAY<T> member's
   element type (hb_csExprElemType), which the C# name has lost. */
static const char * hb_csSendHbType( PHB_EXPR pSend )
{
   PHB_EXPR pRecv;
   const char * szMsg;
   const char * szCls;
   char szKey[ 256 ];

   if( ! pSend || pSend->ExprType != HB_ET_SEND )
      return NULL;
   szMsg = pSend->value.asMessage.szMessage;
   pRecv = pSend->value.asMessage.pObject;
   if( ! szMsg || ! pRecv )
      return NULL;
   if( pRecv->ExprType == HB_ET_VARIABLE &&
       hb_stricmp( pRecv->value.asSymbol.name, "Self" ) == 0 )
   {
      const char * szT = hb_csMemberHbType( szMsg );
      if( szT )
         return szT;
      szCls = s_szCurrentClass[ 0 ] ? s_szCurrentClass : NULL;
   }
   else if( pRecv->ExprType == HB_ET_FUNCALL &&
            pRecv->value.asFunCall.pFunName &&
            pRecv->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
            pRecv->value.asFunCall.pFunName->value.asSymbol.name &&
            s_pRefTab &&
            hb_refTabIsClass( s_pRefTab,
               pRecv->value.asFunCall.pFunName->value.asSymbol.name ) )
      szCls = pRecv->value.asFunCall.pFunName->value.asSymbol.name;
   else
      szCls = hb_csExprCsType( pRecv );  /* a class name passes the map through */

   if( ! szCls )
      return NULL;
   if( hb_fieldTypesClassCanon( szCls ) )
   {
      const char * szTok = hb_fieldTypesMember( szCls, szMsg, NULL );
      if( szTok )
         return hb_fieldTypesHbType( szTok );
   }
   if( s_pRefTab && hb_refTabIsClass( s_pRefTab, szCls ) )
   {
      const char * szRow =
         hb_csClassMethodKey( szCls, szMsg, szKey, sizeof( szKey ) );
      if( szRow )
         return hb_refTabReturnType( s_pRefTab, szRow );
   }
   return NULL;
}

/* A called function's return type, Harbour's name: its reftab row (the
   file-static one first, as every other resolver here), else the
   builtin table */
static const char * hb_csFuncHbType( const char * szFn )
{
   const char * szRet = NULL;
   if( ! szFn )
      return NULL;
   if( s_pRefTab )
   {
      if( hb_csIsFileStaticFunc( szFn ) && s_szFileBase[ 0 ] )
      {
         char szKey[ 256 ];
         hb_snprintf( szKey, sizeof( szKey ), "%s::%s", s_szFileBase, szFn );
         szRet = hb_refTabReturnType( s_pRefTab, szKey );
      }
      if( ! szRet )
         szRet = hb_refTabReturnType( s_pRefTab, szFn );
   }
   return szRet ? szRet : hb_funcTabReturnType( szFn );
}

/* A call's result type, Harbour's name: a generic function's ARRAY<T> is
   the list this call binds T to (hb_csCallBind) */
static const char * hb_csCallHbType( PHB_EXPR pCall )
{
   const char * szFn = pCall->value.asFunCall.pFunName->value.asSymbol.name;
   const char * szRet = hb_csFuncHbType( szFn );
   if( hb_astTypeParamIn( szRet ) )
   {
      const char * aszBind[ HB_AST_TYPEPARAMS ];
      PHB_EXPR pParms = pCall->value.asFunCall.pParms;
      if( pParms && ( pParms->ExprType == HB_ET_LIST ||
                      pParms->ExprType == HB_ET_ARGLIST ||
                      pParms->ExprType == HB_ET_MACROARGLIST ) )
         pParms = pParms->value.asList.pExprList;
      hb_csCallBind( szFn, pParms, aszBind );
      return hb_astTypeParamSubst( szRet, aszBind );
   }
   return szRet;
}

/* The Harbour type of an expression that holds an array or a record: a
   variable's, a member's, a call's, or an element's — of a declared array
   its element type, of a record by a constant subscript its field's type
   (plan C12). NULL when nothing says. */
static const char * hb_csExprHbType( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return NULL;
   switch( pExpr->ExprType )
   {
      case HB_ET_VARIABLE:
      case HB_ET_VARREF:
         return hb_csArgVarType( pExpr->value.asSymbol.name );
      case HB_ET_ALIASVAR:   /* a file static read in a body (MEMVAR->name) */
         if( pExpr->value.asAlias.pVar &&
             pExpr->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
            return hb_csArgVarType( pExpr->value.asAlias.pVar->value.asSymbol.name );
         return NULL;
      case HB_ET_SEND:
         return hb_csSendHbType( pExpr );
      case HB_ET_FUNCALL:
         if( pExpr->value.asFunCall.pFunName &&
             pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
            return hb_csCallHbType( pExpr );
         return NULL;
      case HB_ET_LIST:
      case HB_ET_ARGLIST:
         if( pExpr->value.asList.pExprList && ! pExpr->value.asList.pExprList->pNext )
            return hb_csExprHbType( pExpr->value.asList.pExprList );
         return NULL;
      case HB_ET_ARRAYAT:
      {
         const char * szBase = hb_csExprHbType( pExpr->value.asList.pExprList );
         if( hb_csIsRecordType( szBase ) )
         {
            long l = hb_astConstIndex( pExpr->value.asList.pIndex );
            const HB_REFPARAM * pP = l > 0 ?
               hb_refTabParam( s_pRefTab, szBase, ( int ) l - 1 ) : NULL;
            return pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 ?
                   pP->szType : NULL;
         }
         if( hb_csIsShapeType( szBase ) )
         {
            int iPos = hb_astShapeIndexPos( s_pRefTab, szBase, pExpr->value.asList.pIndex );
            const HB_REFPARAM * pP = iPos ? hb_refTabParam( s_pRefTab, szBase, iPos - 1 ) : NULL;
            return pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 ?
                   pP->szType : NULL;
         }
         if( hb_astHashValueType( szBase ) )
            return hb_astHashValueType( szBase );   /* a typed hash's value */
         return hb_astArrayElemType( szBase );
      }
      default:
         return NULL;
   }
}

/* a shape's name: a class the reftab flags H */
static HB_BOOL hb_csIsShapeType( const char * szType )
{
   return szType && s_pRefTab && hb_astIsShapeType( s_pRefTab, szType );
}

/* A shape's key as the C# field: the key itself, behind `@` when C# keeps
   the word for itself */
static const char * hb_csShapeKeyName( const char * szKey )
{
   static const char * s_aWords[] = {
      "abstract", "as", "base", "bool", "break", "byte", "case", "catch", "char",
      "checked", "class", "const", "continue", "decimal", "default", "delegate",
      "do", "double", "else", "enum", "event", "explicit", "extern", "false",
      "finally", "fixed", "float", "for", "foreach", "goto", "if", "implicit",
      "in", "int", "interface", "internal", "is", "lock", "long", "namespace",
      "new", "null", "object", "operator", "out", "override", "params",
      "private", "protected", "public", "readonly", "ref", "return", "sbyte",
      "sealed", "short", "sizeof", "stackalloc", "static", "string", "struct",
      "switch", "this", "throw", "true", "try", "typeof", "uint", "ulong",
      "unchecked", "unsafe", "ushort", "using", "virtual", "void", "volatile",
      "while" };
   static char s_szBuf[ 96 ];
   HB_SIZE i;
   for( i = 0; i < HB_SIZEOFARRAY( s_aWords ); i++ )
      if( strcmp( szKey, s_aWords[ i ] ) == 0 )
      {
         hb_snprintf( s_szBuf, sizeof( s_szBuf ), "@%s", szKey );
         return s_szBuf;
      }
   return szKey;
}

/* a record's name (plan C12): a class the reftab flags R */
static HB_BOOL hb_csIsRecordType( const char * szType )
{
   return szType && s_pRefTab && ! hb_astIsArrayType( szType ) &&
          hb_refTabIsRecord( s_pRefTab, szType );
}

/* The type a literal about to be emitted must take (s_szLiteralHbType):
   set for a `{ … }` literal going into a record or a declared array,
   cleared for anything else, so no other expression's literal takes it */
static void hb_csExpectLiteral( const char * szHbType, PHB_EXPR pExpr )
{
   while( pExpr && ( pExpr->ExprType == HB_ET_LIST || pExpr->ExprType == HB_ET_ARGLIST ) &&
          pExpr->value.asList.pExprList && ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   s_szLiteralHbType =
      pExpr && szHbType &&
      ( ( pExpr->ExprType == HB_ET_ARRAY &&
          ( hb_astArrayElemType( szHbType ) || hb_csIsRecordType( szHbType ) ) ) ||
        ( pExpr->ExprType == HB_ET_HASH &&
          ( hb_astHashValueType( szHbType ) || hb_csIsShapeType( szHbType ) ) ) ) ?
      szHbType : NULL;
   s_szArrayOfHbType = hb_astIsArrayOfCall( pExpr, szHbType ) ? szHbType : NULL;
   s_szIifHbType = pExpr && pExpr->ExprType == HB_ET_IIF ? szHbType : NULL;
}

/* The elements of a `{ … }` literal, each under its own expected type (a
   record's field at its position, a declared array's element type):
   inline (`a, b, c`) when iInd is 0, else one per line at iInd spaces with
   a comma after each but the last, which gets no newline, so the caller
   closes a record's `)` on its line and an array's `}` under them. A
   nested literal lines its own elements up one level deeper, as a hash's
   values do (HB_ET_HASH); the column is restored after. */
static void hb_csEmitLiteralItems( PHB_EXPR pItem, FILE * yyc, const char * szRecord,
                                   const char * szElem, int iInd )
{
   int iPos = 0;
   int iSaved = s_iExprIndent;

   if( iInd )
      s_iExprIndent = iInd + 4;
   while( pItem )
   {
      if( szRecord )
      {
         const HB_REFPARAM * pP = hb_refTabParam( s_pRefTab, szRecord, iPos++ );
         hb_csExpectLiteral( pP ? pP->szType : NULL, pItem );
      }
      else
         hb_csExpectLiteral( szElem, pItem );
      if( iInd )
         fprintf( yyc, "%*s", iInd, "" );
      hb_csEmitExpr( pItem, yyc, HB_FALSE );
      pItem = pItem->pNext;
      if( pItem )
         fprintf( yyc, iInd ? ",\n" : ", " );
   }
   s_iExprIndent = iSaved;
}

/* T, when pArr is a declared array (ARRAY<T>, FIXED<T>): a variable, a
   member, a call, an element. Harbour's type name; NULL otherwise. */
static const char * hb_csExprElemType( PHB_EXPR pArr )
{
   return hb_astArrayElemType( hb_csExprHbType( pArr ) );
}

/* The class of an element of a declared array — the cast its sends need
   (`((TranLine)aBuffer[i]).nType`) — or NULL */
static const char * hb_csElemClass( PHB_EXPR pElem )
{
   const char * szT;
   if( ! pElem || pElem->ExprType != HB_ET_ARRAYAT )
      return NULL;
   szT = hb_csExprElemType( pElem->value.asList.pExprList );
   if( ! szT )
      return NULL;
   if( s_pRefTab && hb_refTabIsClass( s_pRefTab, szT ) )
      return szT;
   return hb_fieldTypesModelCanon( szT );
}

static const char * hb_csSendCsType( PHB_EXPR pSend )
{
   PHB_EXPR pRecv;
   const char * szMsg;
   const char * szCls;
   char szKey[ 256 ];

   if( ! pSend || pSend->ExprType != HB_ET_SEND )
      return NULL;
   szMsg = pSend->value.asMessage.szMessage;
   pRecv = pSend->value.asMessage.pObject;
   if( ! szMsg || ! pRecv )
      return NULL;
   if( pRecv->ExprType == HB_ET_VARIABLE &&
       hb_stricmp( pRecv->value.asSymbol.name, "Self" ) == 0 )
   {
      const char * szT = hb_csMemberHbType( szMsg );
      if( szT )
         return hb_csKnownCsType( szT );
      szCls = s_szCurrentClass[ 0 ] ? s_szCurrentClass : NULL;
   }
   else if( pRecv->ExprType == HB_ET_FUNCALL &&
            pRecv->value.asFunCall.pFunName &&
            pRecv->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
            pRecv->value.asFunCall.pFunName->value.asSymbol.name &&
            s_pRefTab &&
            hb_refTabIsClass( s_pRefTab,
               pRecv->value.asFunCall.pFunName->value.asSymbol.name ) )
      szCls = pRecv->value.asFunCall.pFunName->value.asSymbol.name;
   else
      szCls = hb_csExprCsType( pRecv );  /* a class name passes the map through */

   if( ! szCls )
      return NULL;
   if( hb_fieldTypesClassCanon( szCls ) )
   {
      const char * szTok = hb_fieldTypesMember( szCls, szMsg, NULL );
      if( szTok )
         return hb_csKnownCsType( hb_fieldTypesHbType( szTok ) );
   }
   if( s_pRefTab && hb_refTabIsClass( s_pRefTab, szCls ) )
   {
      const char * szRow =
         hb_csClassMethodKey( szCls, szMsg, szKey, sizeof( szKey ) );
      if( szRow )
         return hb_csKnownCsType( hb_refTabReturnType( s_pRefTab, szRow ) );
   }
   return NULL;
}

static const char * hb_csExprCsType( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return NULL;
   switch( pExpr->ExprType )
   {
      case HB_ET_STRING:
         return "string";
      case HB_ET_NUMERIC:
         return pExpr->value.asNum.NumType == HB_ET_LONG ? "long" : "decimal";
      case HB_ET_DATE:
         return "DateOnly";
      case HB_ET_TIMESTAMP:
         return "DateTime";
      case HB_ET_LOGICAL:
         return "bool";

      case HB_ET_VARREF:
      case HB_ET_VARIABLE:
         return hb_csKnownCsType(
            hb_csArgVarType( pExpr->value.asSymbol.name ) );

      case HB_ET_SEND:
         return hb_csSendCsType( pExpr );

      case HB_ET_ARRAYAT:
         /* an element of a declared array is its element type */
         return hb_csKnownCsType( hb_csExprElemType( pExpr->value.asList.pExprList ) );

      case HB_ET_FUNCALL:
         if( pExpr->value.asFunCall.pFunName &&
             pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
             pExpr->value.asFunCall.pFunName->value.asSymbol.name )
         {
            /* Min(), Max(), Abs() and Mod() of longs bind HbRuntime's long
               overload */
            if( hb_astWholeInWholeOut( pExpr->value.asFunCall.pFunName->value.asSymbol.name ) )
            {
               PHB_EXPR pArg = pExpr->value.asFunCall.pParms;
               int n = 0;
               if( pArg && ( pArg->ExprType == HB_ET_LIST || pArg->ExprType == HB_ET_ARGLIST ) )
                  pArg = pArg->value.asList.pExprList;
               for( ; pArg; pArg = pArg->pNext, n++ )
                  if( pArg->ExprType == HB_ET_NONE || ! hb_csExprIsCsIntegral( pArg ) )
                     break;
               if( ! pArg && n > 0 )
                  return "long";
            }
            /* reftab row — the file-static one first, as every other
               resolver here — then the builtin table */
            return hb_csKnownCsType( hb_csCallHbType( pExpr ) );
         }
         return NULL;

      case HB_ET_LIST:
      case HB_ET_ARGLIST:
         if( pExpr->value.asList.pExprList &&
             ! pExpr->value.asList.pExprList->pNext )
            return hb_csExprCsType( pExpr->value.asList.pExprList );
         return NULL;

      case HB_ET_IIF:
      {
         /* the type its two branches share, as hbtypes.c reads an IIF:
            a concatenation ending `+ iif( l, "1", "0" )` is a string, so
            ordering two of them takes StrCmp (buffcons.prg's ASort block),
            where `<` on two dynamics found no operator at run time */
         PHB_EXPR pCond = pExpr->value.asList.pExprList;
         PHB_EXPR pThen = pCond ? pCond->pNext : NULL;
         PHB_EXPR pElse = pThen ? pThen->pNext : NULL;
         const char * szThen = hb_csExprCsType( pThen );
         const char * szElse = hb_csExprCsType( pElse );
         if( szThen && szElse && strcmp( szThen, szElse ) == 0 )
            return szThen;
         return NULL;
      }

      case HB_EO_PLUS:
      case HB_EO_MINUS:
      {
         const char * szL = hb_csExprCsType( pExpr->value.asOperator.pLeft );
         const char * szR = hb_csExprCsType( pExpr->value.asOperator.pRight );
         HB_BOOL fLDate = hb_csCsTypeIs( szL, "DateOnly" );
         HB_BOOL fRDate = hb_csCsTypeIs( szR, "DateOnly" );
         if( fLDate && fRDate )
            return pExpr->ExprType == HB_EO_MINUS ? "decimal" : NULL;
         if( fLDate || ( fRDate && pExpr->ExprType == HB_EO_PLUS ) )
            return "DateOnly";
         if( hb_csCsTypeIs( szL, "string" ) && hb_csCsTypeIs( szR, "string" ) )
            return "string";
         if( hb_csCsTypeIsNumber( szL ) && hb_csCsTypeIsNumber( szR ) )
            return hb_csCsTypeIs( szL, "long" ) && hb_csCsTypeIs( szR, "long" )
                   ? "long" : "decimal";
         return NULL;
      }

      case HB_EO_MULT:
      case HB_EO_MOD:
      case HB_EO_DIV:
      case HB_EO_POWER:
      {
         const char * szL = hb_csExprCsType( pExpr->value.asOperator.pLeft );
         const char * szR = hb_csExprCsType( pExpr->value.asOperator.pRight );
         if( ! hb_csCsTypeIsNumber( szL ) || ! hb_csCsTypeIsNumber( szR ) )
            return NULL;
         if( ( pExpr->ExprType == HB_EO_MULT || pExpr->ExprType == HB_EO_MOD ) &&
             hb_csCsTypeIs( szL, "long" ) && hb_csCsTypeIs( szR, "long" ) )
            return "long";
         return "decimal";
      }

      default:
         return NULL;
   }
}

/* The C# signature of a codeblock (not `{|...|}`, whose shape is fixed),
   as `Func<P1, ..., R>` into szFunc; each parameter's Harbour type, NULL
   for none, into aszHb (HB_CS_MAXCBPARAMS entries). A parameter takes what
   its name says (`aLine` an array, `oPLUTable` its model); a parameter
   whose name says nothing, among the first nElem, takes szElem, the
   element type of the declared array the block scans, unless that is a
   value type, which would turn a NIL element into a zero. The result is
   the body's last expression's type where it is certain: a comparison or
   a logical operator yields a logical whatever its operands; otherwise
   the probe's type of a statically typed scalar. An element of an array
   is `dynamic` in C# and may be NIL, so it stays `dynamic`. The result is
   probed with the parameters in scope, so `{|cName| cName}` is a string.
   HbRuntime's InvokeBlock converts a number to a typed parameter. */
static void hb_csBlockSig( PHB_EXPR pBlock, const char * szElem, int nElem,
                           const char ** aszHb, char * szFunc, HB_SIZE nSize )
{
   PHB_CBVAR pVar;
   PHB_EXPR pLast;
   const char * szRes = NULL;
   HB_SIZE nOff;
   int n = 0, j;

   for( j = 0; j < HB_CS_MAXCBPARAMS; j++ )
      aszHb[ j ] = NULL;
   if( szElem && hb_csIsValueType( szElem ) )
      szElem = NULL;
   for( pVar = pBlock->value.asCodeblock.pLocals; pVar; pVar = pVar->pNext, n++ )
   {
      const char * szType = hb_astInferType( pVar->szName, NULL );
      if( strcmp( hb_csTypeMap( szType ), "dynamic" ) == 0 )
         szType = ( szElem && n < nElem ) ? szElem : NULL;
      /* an `a` name takes the record or the list the array's rows are, as
         an `a` local does: `{ |aRow| aRow[ ROW_NAME ] == c }` over a list
         of records */
      else if( szElem && n < nElem && szType && hb_stricmp( szType, "ARRAY" ) == 0 &&
               ( hb_csIsRecordType( szElem ) || hb_astIsArrayType( szElem ) ) )
         szType = szElem;
      if( n < HB_CS_MAXCBPARAMS )
         aszHb[ n ] = szType;
   }

   /* the result, with the parameters in scope */
   pLast = pBlock->value.asCodeblock.pExprList;
   while( pLast && pLast->pNext )
      pLast = pLast->pNext;
   while( pLast && ( pLast->ExprType == HB_ET_LIST || pLast->ExprType == HB_ET_ARGLIST ) &&
          pLast->value.asList.pExprList && ! pLast->value.asList.pExprList->pNext )
      pLast = pLast->value.asList.pExprList;
   if( pLast && s_iCbScope < HB_CS_MAXCBSCOPE )
   {
      s_apCbScope[ s_iCbScope ] = pBlock->value.asCodeblock.pLocals;
      for( j = 0; j < HB_CS_MAXCBPARAMS; j++ )
         s_aszCbType[ s_iCbScope ][ j ] = aszHb[ j ];
      s_iCbScope++;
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
            szRes = "bool";
            break;
         case HB_ET_ARRAYAT:
            break;
         default:
         {
            /* a procedure's value is NIL: the result stays dynamic */
            const char * szCs = hb_csIsProcedureCall( pLast ) ? NULL
                                : hb_csExprCsType( pLast );
            if( szCs && ( strcmp( szCs, "string" ) == 0 || strcmp( szCs, "decimal" ) == 0 ||
                          strcmp( szCs, "long" ) == 0 || strcmp( szCs, "bool" ) == 0 ||
                          strcmp( szCs, "DateOnly" ) == 0 || strcmp( szCs, "DateTime" ) == 0 ) )
               szRes = szCs;
            break;
         }
      }
      s_iCbScope--;
   }

   nOff = hb_snprintf( szFunc, nSize, "Func<" );
   for( j = 0; j < n && nOff < nSize; j++ )
      nOff += hb_snprintf( szFunc + nOff, nSize - nOff, "%s, ",
                           j < HB_CS_MAXCBPARAMS ? hb_csTypeMap( aszHb[ j ] ) : "dynamic" );
   if( nOff < nSize )
      hb_snprintf( szFunc + nOff, nSize - nOff, "%s>", szRes ? szRes : "dynamic" );
}

/* A class of the program or an ORM model */
static HB_BOOL hb_csIsClassOrModel( const char * sz )
{
   return sz && ( hb_csIsClassName( sz ) || hb_fieldTypesClassCanon( sz ) );
}

/* A downcast (plan C11): pVal is statically a class - a typed variable, a
   member, a call's result - and a proper ancestor of szTarget, the class
   of the slot it goes into: a name or a declaration of a subclass given
   its parent (`oItemTranLine := oLine`, oLine a TranLine). C# converts a
   base to a derived class only by a cast, and Harbour has none to write;
   the slot's name or declaration is the claim. Returns the C# type to cast
   to, or NULL. An element of a list of a class is one too
   (`oItemTranLine := aBuffer[ i ]`, aBuffer a List<TranLine>); an element
   of a List<dynamic> has no class and converts by itself. */
static const char * hb_csDowncastTo( const char * szTarget, PHB_EXPR pVal )
{
   const char * szVal;

   if( ! szTarget || ! pVal || ! s_pRefTab )
      return NULL;
   while( ( pVal->ExprType == HB_ET_LIST || pVal->ExprType == HB_ET_ARGLIST ) &&
          pVal->value.asList.pExprList && ! pVal->value.asList.pExprList->pNext )
      pVal = pVal->value.asList.pExprList;
   if( pVal->ExprType != HB_ET_VARIABLE && pVal->ExprType != HB_ET_SEND &&
       pVal->ExprType != HB_ET_FUNCALL && pVal->ExprType != HB_ET_ARRAYAT )
      return NULL;
   /* `Class():New( … )` is emitted as the class itself (`new Class()`,
      `(Class)new Class().New( … )`, HbRuntime.Initialised()), whatever
      its method's row says: an inherited New() returns the parent */
   szVal = hb_csIsConstructor( pVal );
   if( ! szVal )
      szVal = hb_csExprCsType( pVal );
   if( ! szVal || hb_stricmp( szVal, szTarget ) == 0 ||
       ! hb_csIsClassOrModel( szTarget ) || ! hb_csIsClassOrModel( szVal ) ||
       ! hb_refTabIsKindOf( s_pRefTab, szTarget, szVal ) )
      return NULL;
   return hb_csTypeMap( szTarget );
}

/* The Harbour type of an assignment's target: a variable's, a member's
   (`::oItem`, `oX:oItem`), an element's (of a declared array, of a record
   by a constant subscript); NULL when nothing says */
static const char * hb_csAssignTargetHbType( PHB_EXPR pLeft )
{
   if( ! pLeft )
      return NULL;
   if( pLeft->ExprType == HB_ET_VARIABLE )
      return hb_csArgVarType( pLeft->value.asSymbol.name );
   if( pLeft->ExprType == HB_ET_SEND )
      return hb_csSendHbType( pLeft );
   if( pLeft->ExprType == HB_ET_ALIASVAR &&
       pLeft->value.asAlias.pVar &&
       pLeft->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
      return hb_csArgVarType( pLeft->value.asAlias.pVar->value.asSymbol.name );
   if( pLeft->ExprType == HB_ET_ARRAYAT )
      return hb_csExprHbType( pLeft );
   return NULL;
}

/* The downcast an assignment needs: into a variable by its type, into a
   member (`::oItem := oLine`, `oX:oItem := oLine`) by the member's */
static const char * hb_csAssignDowncast( PHB_EXPR pLeft, PHB_EXPR pRight )
{
   if( ! pLeft || ! pRight || pLeft->ExprType == HB_ET_ARRAYAT )
      return NULL;
   return hb_csDowncastTo( hb_csAssignTargetHbType( pLeft ), pRight );
}

/* Date arithmetic. C# DateOnly has none of Harbour's operators
   (CS0019), so: `d1 - d2` — the day count, a number — emits
   `(decimal)(d1.DayNumber - d2.DayNumber)` (decimal, not int, so a
   later `/` keeps Harbour's float division); `d + n`, `n + d`, `d - n`
   emit `d.AddDays( (int)( n ) )`; `d += n` / `d -= n` become
   `d = d.AddDays( ... )`. Fires whenever the date operand is
   statically DateOnly — the other side may be unresolved, since
   Harbour admits nothing but a number there and `(int)` of a dynamic
   binds at runtime. TIMESTAMP (DateTime) is left alone: no corpus
   site, and its Harbour arithmetic is in fractional days. Returns
   HB_FALSE when this is not a date expression and the caller emits
   the plain operator. */
static HB_BOOL hb_csEmitDateArith( PHB_EXPR pExpr, FILE * yyc, HB_BOOL fParen )
{
   PHB_EXPR pL = pExpr->value.asOperator.pLeft;
   PHB_EXPR pR = pExpr->value.asOperator.pRight;
   const char * szL = hb_csExprCsType( pL );
   const char * szR = hb_csExprCsType( pR );
   HB_BOOL fLDate = hb_csCsTypeIs( szL, "DateOnly" );
   HB_BOOL fRDate = hb_csCsTypeIs( szR, "DateOnly" );
   int iOp = pExpr->ExprType;

   if( ! pL || ! pR )
      return HB_FALSE;

   if( iOp == HB_EO_MINUS && fLDate && fRDate )
   {
      fprintf( yyc, "(decimal)(" );
      hb_csEmitExpr( pL, yyc, HB_TRUE );
      fprintf( yyc, ".DayNumber - " );
      hb_csEmitExpr( pR, yyc, HB_TRUE );
      fprintf( yyc, ".DayNumber)" );
      return HB_TRUE;
   }
   if( ( iOp == HB_EO_PLUS || iOp == HB_EO_MINUS ) && fLDate && ! fRDate )
   {
      hb_csEmitExpr( pL, yyc, HB_TRUE );
      fprintf( yyc, ".AddDays(%s(int)(", iOp == HB_EO_MINUS ? "-" : "" );
      hb_csEmitExpr( pR, yyc, HB_FALSE );
      fprintf( yyc, "))" );
      return HB_TRUE;
   }
   if( iOp == HB_EO_PLUS && fRDate && ! fLDate )
   {
      /* n + d: commutative in Harbour */
      hb_csEmitExpr( pR, yyc, HB_TRUE );
      fprintf( yyc, ".AddDays((int)(" );
      hb_csEmitExpr( pL, yyc, HB_FALSE );
      fprintf( yyc, "))" );
      return HB_TRUE;
   }
   if( ( iOp == HB_EO_PLUSEQ || iOp == HB_EO_MINUSEQ ) && fLDate && ! fRDate )
   {
      if( fParen )
         fprintf( yyc, "(" );
      hb_csEmitExpr( pL, yyc, HB_FALSE );
      fprintf( yyc, " = " );
      hb_csEmitExpr( pL, yyc, HB_TRUE );
      fprintf( yyc, ".AddDays(%s(int)(", iOp == HB_EO_MINUSEQ ? "-" : "" );
      hb_csEmitExpr( pR, yyc, HB_FALSE );
      fprintf( yyc, "))" );
      if( fParen )
         fprintf( yyc, ")" );
      return HB_TRUE;
   }
   return HB_FALSE;
}

/* `c1 < c2` and kin. C# string has no ordering operators (CS0019),
   and the DLR has none for a dynamic holding a string either, so the
   comparison becomes `HbRuntime.StrCmp( a, b ) <op> 0` — StrCmp is an
   exact, ordinal comparison: Harbour's SET EXACT OFF rule, under which
   a longer left operand carrying the right as a prefix is EQUAL, is
   deliberately not reproduced (Alex, 2026-09-19). Fires
   when one operand is statically a string and the other a string or
   unresolved (a flag value, a dynamic member): Harbour raises on
   anything but a string there. `==` stays `==`; `=` never gets here,
   the grammar refuses it (E0100). */

/* An operand the program leaves untyped (an `x` name, an element of a
   plain array, a function that answers any type) against another such
   or one of no known type may be two strings when the line runs, so
   they go to `HbRuntime.Cmp( a, b ) <op> 0`, which orders strings as
   StrCmp does and leaves the rest to the runtime binder (EasiPOS's ORM
   compared a string scope, `xValue <= ::xBottomScope`, and stopped with
   Harbour's argument error for `<=`). Two operands the emitter merely
   cannot name (a record's member, an assignment's value) keep the
   operator: C# knows their types. */
static HB_BOOL hb_csExprIsUntyped( PHB_EXPR pExpr )
{
   const char * szName = NULL;

   if( ! pExpr )
      return HB_FALSE;
   switch( pExpr->ExprType )
   {
      case HB_ET_VARIABLE:
      {
         /* an `x` local, which C# declares dynamic, and a block's parameter
            of no type; a name all in capitals is a #define's constant,
            typed where it is declared */
         const char * szCs = hb_csExprCsType( pExpr );
         const char * sz = pExpr->value.asSymbol.name;
         if( hb_csCsTypeIs( szCs, "dynamic" ) )
            return HB_TRUE;
         if( szCs || ! sz )
            return HB_FALSE;
         for( ; *sz; sz++ )
            if( *sz >= 'a' && *sz <= 'z' )
               return HB_TRUE;
         return HB_FALSE;
      }

      case HB_ET_ARRAYAT:
         return hb_csCsTypeIs( hb_csExprCsType( pExpr->value.asList.pExprList ), "List<dynamic>" );

      case HB_ET_FUNCALL:
      {
         /* a function that answers any type, Eval() among them */
         const char * szHb = hb_csExprHbType( pExpr );
         return szHb && hb_stricmp( szHb, "USUAL" ) == 0;
      }

      case HB_ET_SEND:
         /* an `x` member, and what a block or a function pointer answers */
         szName = pExpr->value.asMessage.szMessage;
         if( ! szName )
            return HB_FALSE;
         if( pExpr->value.asMessage.pParms )
            return hb_stricmp( szName, "exec" ) == 0 || hb_stricmp( szName, "eval" ) == 0;
         return ( szName[ 0 ] == 'x' || szName[ 0 ] == 'X' ) &&
                szName[ 1 ] >= 'A' && szName[ 1 ] <= 'Z';

      default:
         return HB_FALSE;
   }
}

static HB_BOOL hb_csEmitStrOrder( PHB_EXPR pExpr, FILE * yyc )
{
   PHB_EXPR pL = pExpr->value.asOperator.pLeft;
   PHB_EXPR pR = pExpr->value.asOperator.pRight;
   const char * szL = hb_csExprCsType( pL );
   const char * szR = hb_csExprCsType( pR );
   HB_BOOL fLStr = hb_csCsTypeIs( szL, "string" );
   HB_BOOL fRStr = hb_csCsTypeIs( szR, "string" );

   HB_BOOL fLUntyped, fRUntyped;

   if( ! pL || ! pR )
      return HB_FALSE;
   fLUntyped = hb_csExprIsUntyped( pL );
   fRUntyped = hb_csExprIsUntyped( pR );
   if( ( fLUntyped && ( fRUntyped || ! szR ) ) || ( fRUntyped && ! szL ) )
   {
      fprintf( yyc, "%s(", hb_csRuntime( "Cmp" ) );
      hb_csEmitExpr( pL, yyc, HB_FALSE );
      fprintf( yyc, ", " );
      hb_csEmitExpr( pR, yyc, HB_FALSE );
      fprintf( yyc, ")%s0", hb_csOperatorStr( pExpr->ExprType ) );
      return HB_TRUE;
   }
   if( ! ( ( fLStr && ( fRStr || ! szR ) ) || ( fRStr && ! szL ) ) )
      return HB_FALSE;
   fprintf( yyc, "%s(", hb_csRuntime( "StrCmp" ) );
   hb_csEmitExpr( pL, yyc, HB_FALSE );
   fprintf( yyc, ", " );
   hb_csEmitExpr( pR, yyc, HB_FALSE );
   fprintf( yyc, ")%s0", hb_csOperatorStr( pExpr->ExprType ) );
   return HB_TRUE;
}

/* One expression of a codeblock `{|| a, b, c }` that is not its last,
   as a statement of the lambda's body. Harbour evaluates it and drops
   its value; C# takes only an assignment, a call, ++/-- or `new` as a
   statement (CS0201). So a value with no effect is dropped as an
   expression statement is (a parameterless send too, with the same
   W0016), a call, an assignment or a step is a statement as it
   stands, an IIF becomes if/else over the same rule, and any other
   value is evaluated into a discard, `_ = a > b;`. */
static void hb_csEmitBlockStmt( PHB_EXPR pExpr, FILE * yyc )
{
   while( pExpr && pExpr->ExprType == HB_ET_LIST &&
          pExpr->value.asList.pExprList &&
          ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   if( ! pExpr )
      return;
   switch( pExpr->ExprType )
   {
      case HB_ET_NONE:
      case HB_ET_VARIABLE: case HB_ET_VARREF:
      case HB_ET_NUMERIC:  case HB_ET_STRING:
      case HB_ET_LOGICAL:  case HB_ET_NIL:
      case HB_ET_DATE:     case HB_ET_TIMESTAMP:
      case HB_ET_ARRAYAT:  case HB_ET_SELF:
         return;
      case HB_ET_SEND:
         if( ! pExpr->value.asMessage.pParms )
         {
            char szDesc[ 160 ];
            hb_snprintf( szDesc, sizeof( szDesc ),
                         "parameterless send in a codeblock (:%s) — dispatch dropped",
                         pExpr->value.asMessage.szMessage ?
                            pExpr->value.asMessage.szMessage : "?" );
            hb_csWarnUnsupported( szDesc );
            return;
         }
         break;
      case HB_ET_IIF:
         if( pExpr->value.asList.pExprList )
         {
            PHB_EXPR pCond  = pExpr->value.asList.pExprList;
            PHB_EXPR pTrue  = pCond->pNext;
            PHB_EXPR pFalse = pTrue ? pTrue->pNext : NULL;
            fprintf( yyc, "if (" );
            hb_csEmitExpr( pCond, yyc, HB_FALSE );
            if( hb_csConditionNeedsBoolUnwrap( pCond ) )
               fprintf( yyc, " == true" );
            fprintf( yyc, ") { " );
            hb_csEmitBlockStmt( pTrue, yyc );
            fprintf( yyc, "} else { " );
            hb_csEmitBlockStmt( pFalse, yyc );
            fprintf( yyc, "} " );
            return;
         }
         break;
      case HB_ET_FUNCALL:
      case HB_EO_ASSIGN: case HB_EO_PLUSEQ: case HB_EO_MINUSEQ:
      case HB_EO_MULTEQ: case HB_EO_DIVEQ:  case HB_EO_MODEQ:
      case HB_EO_EXPEQ:
      case HB_EO_PREINC: case HB_EO_PREDEC:
      case HB_EO_POSTINC: case HB_EO_POSTDEC:
         break;
      default:
         fprintf( yyc, "_ = " );
         break;
   }
   hb_csEmitExpr( pExpr, yyc, HB_FALSE );
   fprintf( yyc, "; " );
}

/* ---- Expression emitter ---- */

/* A Harbour string is bytes and the program's code page is
   UTF8EX, so a literal's bytes are text where they are UTF-8,
   and are written as that text: "Signaturzähler", "€/kg".
   A byte that is not UTF-8 (a printer's control byte, a
   source still in Windows-1252) is the char HbRuntime
   carries a byte in, U+F780 to U+F7FF (HbBytes), so the
   string's bytes are the literal's whatever they are. A
   sequence that would decode to one of those chars is kept
   as bytes too. */
/* Set while a statement made under `#pragma TEXTHIDDEN=1` is emitted */
static HB_BOOL s_fHidden = HB_FALSE;

/* A string literal of such a statement: its bytes, each XORed with a
   value that changes along the string, for HbRuntime's HbHiddenText()
   to turn back. The text is in no string table of the assembly. */
static void hb_csEmitHiddenString( const char * s, HB_SIZE nLen, FILE * yyc )
{
   HB_SIZE n;

   fprintf( yyc, "HbHiddenText(new byte[] { " );
   for( n = 0; n < nLen; n++ )
      fprintf( yyc, "%s0x%02X", n ? ", " : "",
               ( unsigned int ) ( ( unsigned char ) s[ n ] ^
                                  ( unsigned char ) ( 0xA7 + n * 31 ) ) );
   fprintf( yyc, " })" );
}

static void hb_csEmitStringLiteral( const char * s, HB_SIZE nLen, FILE * yyc )
{
   HB_SIZE n;

   if( s_fHidden && nLen > 0 )
   {
      hb_csEmitHiddenString( s, nLen, yyc );
      return;
   }

   fputc( '"', yyc );
   for( n = 0; n < nLen; n++ )
   {
      unsigned char c = ( unsigned char ) s[ n ];
      switch( c )
      {
         case '"':  fprintf( yyc, "\\\"" ); break;
         case '\\': fprintf( yyc, "\\\\" ); break;
         case '\n': fprintf( yyc, "\\n" ); break;
         case '\r': fprintf( yyc, "\\r" ); break;
         case '\t': fprintf( yyc, "\\t" ); break;
         default:
            if( c >= 0x20 && c <= 0x7E )
               fputc( c, yyc );
            else if( c < 0x80 )
               fprintf( yyc, "\\u%04X", ( unsigned int ) c );
            else
            {
               /* the UTF-8 sequence that starts here, if one does */
               int iMore = c >= 0xC2 && c <= 0xDF ? 1 :
                           c >= 0xE0 && c <= 0xEF ? 2 :
                           c >= 0xF0 && c <= 0xF4 ? 3 : 0;
               unsigned long ulCode = iMore == 1 ? ( c & 0x1F ) :
                                      iMore == 2 ? ( c & 0x0F ) : ( c & 0x07 );
               HB_BOOL fText = iMore > 0 && n + iMore < nLen;
               int j;
               for( j = 1; fText && j <= iMore; j++ )
               {
                  unsigned char cNext = ( unsigned char ) s[ n + j ];
                  if( ( cNext & 0xC0 ) != 0x80 )
                     fText = HB_FALSE;
                  else
                     ulCode = ( ulCode << 6 ) | ( cNext & 0x3F );
               }
               if( fText &&
                   ( ( iMore == 2 && ulCode < 0x800 ) ||
                     ( iMore == 3 && ulCode < 0x10000 ) ||
                     ulCode > 0x10FFFF ||
                     ( ulCode >= 0xD800 && ulCode <= 0xDFFF ) ||
                     ( ulCode >= 0xF780 && ulCode <= 0xF7FF ) ) )
                  fText = HB_FALSE;
               if( ! fText )
                  fprintf( yyc, "\\uF7%02X", ( unsigned int ) c );
               else if( ulCode < 0xA0 )
               {
                  /* a C1 control: not to be read as a character */
                  fprintf( yyc, "\\u%04lX", ulCode );
                  n += iMore;
               }
               else
               {
                  for( j = 0; j <= iMore; j++ )
                     fputc( ( unsigned char ) s[ n + j ], yyc );
                  n += iMore;
               }
            }
            break;
      }
   }
   fputc( '"', yyc );
}

/* The bytes of an expression that is constant bytes: a string literal,
   Chr() or hb_BChar() of a numeric literal, or those joined with `+`.
   pnLeaf counts the pieces, aEnd[ i ] is where piece i ends. */
#define HB_CS_MAXCONSTBYTES   1024
#define HB_CS_MAXCONSTLEAVES  64

static HB_BOOL hb_csConstBytes( PHB_EXPR pExpr, char * szBuf, HB_SIZE * pnLen,
                                HB_SIZE * aEnd, int * pnLeaf )
{
   if( ! pExpr )
      return HB_FALSE;
   /* ( x ) */
   while( pExpr->ExprType == HB_ET_LIST && pExpr->value.asList.pExprList &&
          ! pExpr->value.asList.pExprList->pNext )
      pExpr = pExpr->value.asList.pExprList;
   if( pExpr->ExprType == HB_EO_PLUS )
      return hb_csConstBytes( pExpr->value.asOperator.pLeft, szBuf, pnLen, aEnd, pnLeaf ) &&
             hb_csConstBytes( pExpr->value.asOperator.pRight, szBuf, pnLen, aEnd, pnLeaf );
   if( *pnLeaf >= HB_CS_MAXCONSTLEAVES )
      return HB_FALSE;
   if( pExpr->ExprType == HB_ET_STRING )
   {
      if( *pnLen + pExpr->nLength > HB_CS_MAXCONSTBYTES )
         return HB_FALSE;
      memcpy( szBuf + *pnLen, pExpr->value.asString.string, pExpr->nLength );
      *pnLen += pExpr->nLength;
   }
   else if( pExpr->ExprType == HB_ET_FUNCALL &&
            pExpr->value.asFunCall.pFunName &&
            pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
            ( hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "CHR" ) == 0 ||
              hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "HB_BCHAR" ) == 0 ) )
   {
      PHB_EXPR pArg = hb_csFunCallArgHead( pExpr );
      int iValue;
      while( pArg && ! pArg->pNext && pArg->ExprType == HB_ET_LIST &&
             pArg->value.asList.pExprList && ! pArg->value.asList.pExprList->pNext )
         pArg = pArg->value.asList.pExprList;
      if( ! pArg || pArg->pNext || pArg->ExprType != HB_ET_NUMERIC ||
          *pnLen + 1 > HB_CS_MAXCONSTBYTES )
         return HB_FALSE;
      iValue = pArg->value.asNum.NumType == HB_ET_LONG
         ? ( int ) pArg->value.asNum.val.l : ( int ) pArg->value.asNum.val.d;
      /* Chr() is a byte only where it is ASCII: above that it is the
         character, which is not a constant byte */
      if( ( iValue < 0 || iValue > 127 ) &&
          hb_stricmp( pExpr->value.asFunCall.pFunName->value.asSymbol.name, "CHR" ) == 0 )
         return HB_FALSE;
      szBuf[ ( *pnLen )++ ] = ( char ) ( iValue & 0xFF );
   }
   else
      return HB_FALSE;
   aEnd[ ( *pnLeaf )++ ] = *pnLen;
   return HB_TRUE;
}

/* Harbour's compiler folds hb_BChar() of a constant into a byte and joins
   constant strings: `hb_BChar( 0xEF ) + hb_BChar( 0xBB ) + hb_BChar( 0xBF )`
   is the three bytes of a byte order mark, one character. (Chr(), Len(),
   Asc() and At() of constants it leaves to run time: EasiPOS compiles with
   -ku, so that a constant means what a variable does.) The C# keeps the
   calls, for the reader, and writes a run of constant bytes as one
   literal only where bytes of different pieces spell a character
   together, which the pieces joined at run time would not be. */
static HB_BOOL hb_csEmitConstBytes( PHB_EXPR pExpr, FILE * yyc )
{
   char szBuf[ HB_CS_MAXCONSTBYTES ];
   HB_SIZE aEnd[ HB_CS_MAXCONSTLEAVES ];
   HB_SIZE nLen = 0, n;
   int nLeaf = 0, iLeaf = 0;

   if( pExpr->ExprType != HB_EO_PLUS )
      return HB_FALSE;
   if( ! hb_csConstBytes( pExpr, szBuf, &nLen, aEnd, &nLeaf ) )
      return HB_FALSE;

   for( n = 0; n < nLen; n++ )
   {
      unsigned char c = ( unsigned char ) szBuf[ n ];
      int iMore = c >= 0xC2 && c <= 0xDF ? 1 : c >= 0xE0 && c <= 0xEF ? 2 :
                  c >= 0xF0 && c <= 0xF4 ? 3 : 0;
      int j;
      while( iLeaf < nLeaf && aEnd[ iLeaf ] <= n )
         iLeaf++;
      if( iMore == 0 || n + iMore >= nLen || n + iMore < aEnd[ iLeaf ] )
         continue;
      for( j = 1; j <= iMore; j++ )
         if( ( ( unsigned char ) szBuf[ n + j ] & 0xC0 ) != 0x80 )
            break;
      if( j > iMore )
      {
         hb_csEmitStringLiteral( szBuf, nLen, yyc );
         return HB_TRUE;
      }
   }
   return HB_FALSE;
}

static void hb_csEmitExpr( PHB_EXPR pExpr, FILE * yyc, HB_BOOL fParen )
{
   /* A SEND parks the ref-shim map armed for it here while its receiver
      expression is emitted (see case HB_ET_SEND). */
   const HB_BOOL * aSendShim = NULL;
   int iSendShimBase = 0;

   if( ! pExpr )
      return;

   /* `fX := @Name()`, fX declared `AS FUNCTION Model` */
   if( pExpr->ExprType == HB_EO_ASSIGN && pExpr->value.asOperator.pLeft &&
       pExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE &&
       pExpr->value.asOperator.pRight &&
       pExpr->value.asOperator.pRight->ExprType == HB_ET_FUNREF &&
       pExpr->value.asOperator.pRight->value.asSymbol.name )
   {
      const char * szModel = hb_csFuncModel(
         hb_csArgVarType( pExpr->value.asOperator.pLeft->value.asSymbol.name ) );
      if( szModel )
      {
         hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_FALSE );
         fprintf( yyc, " = " );
         hb_csEmitFunRefAs( szModel, pExpr->value.asOperator.pRight->value.asSymbol.name, yyc );
         return;
      }
   }

   /* `Array( n )` for a typed list: that list, n blanks of its element
      type (HbRuntime's ArrayOf<T>()) */
   {
      const char * szArrayOf = s_szArrayOfHbType;
      s_szArrayOfHbType = NULL;
      if( szArrayOf && hb_astIsArrayOfCall( pExpr, szArrayOf ) )
      {
         fprintf( yyc, "ArrayOf<%s>(", hb_csTypeMap( hb_astArrayElemType( szArrayOf ) ) );
         hb_csEmitExpr( hb_csFunCallArgHead( pExpr ), yyc, HB_FALSE );
         fprintf( yyc, ")" );
         return;
      }
   }

   /* A funcall hoisted out of this expression: emit the temp that already
      holds its result instead of re-emitting (and re-evaluating) the call. */
   if( pExpr == s_pHoistCall && s_szHoistVar[ 0 ] )
   {
      fprintf( yyc, "%s", s_szHoistVar );
      return;
   }

   if( hb_csEmitConstBytes( pExpr, yyc ) )
      return;

   switch( pExpr->ExprType )
   {
      case HB_ET_NONE:
         break;

      case HB_ET_NIL:
         fprintf( yyc, "null" );
         break;

      case HB_ET_NUMERIC:
         if( pExpr->value.asNum.NumType == HB_ET_LONG )
            fprintf( yyc, "%" HB_PF64 "d", pExpr->value.asNum.val.l );
         else
            fprintf( yyc, "%.*fm", pExpr->value.asNum.bDec,
                     pExpr->value.asNum.val.d );
         break;

      case HB_ET_STRING:
         hb_csEmitStringLiteral( pExpr->value.asString.string, pExpr->nLength, yyc );
         break;

      case HB_ET_LOGICAL:
         fprintf( yyc, "%s", pExpr->value.asLogical ? "true" : "false" );
         break;

      case HB_ET_SELF:
         fprintf( yyc, "this" );
         break;

      case HB_ET_VARIABLE:
      case HB_ET_VARREF:
         {
            const char * szVarName = pExpr->value.asSymbol.name;
            const char * szLocal   = hb_csResolveLocal( szVarName );
            if( hb_stricmp( szVarName, "Self" ) == 0 )
               fprintf( yyc, "this" );
            else if( szLocal == NULL &&
                     s_pRefTab && hb_refTabIsPublic( s_pRefTab, szVarName ) )
            {
               /* PUBLIC variable reference — the owning .prg emits a
                  single `public static dynamic <name>;` field on the
                  merged Program partial, so references in THIS file
                  resolve bare. Prioritised above the STATIC/MEMVAR
                  mangling branches: a `MEMVAR aX` declaration in a
                  file that also references a PUBLIC `aX` should hit
                  the shared public field, not an isolated per-file
                  mangled shadow. Emits the caller's casing — PUBLIC
                  canonicalisation would need an API on hb_refTab to
                  fetch the declared name; currently a bool probe. */
               fprintf( yyc, "%s", szVarName );
            }
            else if( szLocal == NULL && hb_csIsFileStatic( szVarName ) )
            {
               /* STATIC reference — rewrite to the mangled class field
                  name (file-unique; function-scope statics also carry
                  their owner function). A local with the same name in
                  the current scope shadows the static, matching
                  Harbour's rule. Declaration-site casing so drifted-
                  case references collapse onto the single field. */
               char szFld[ 256 ];
               fprintf( yyc, "%s",
                        hb_csStaticFieldName(
                           hb_csFileStaticIdx( szVarName ),
                           szFld, sizeof( szFld ) ) );
            }
            else if( szLocal == NULL && hb_csIsFileMemvar( szVarName ) )
            {
               /* File-scope MEMVAR reference — same file-base mangling
                  as STATIC. Locals still shadow. */
               fprintf( yyc, "%s_%s", s_szFileBase,
                        hb_csFileMemvarCanon( szVarName ) );
            }
            else if( szLocal )
            {
               /* Local or parameter — emit the spelling captured at
                  the declaration site. Harbour source commonly drifts
                  case across references (oPLU vs oPlu) against a
                  single LOCAL/PARAMETER declaration; collapsing to
                  the declared form here eliminates the whole class
                  of CS0103 that would otherwise surface per-reference
                  (each mis-cased call site is a distinct C# name).
                  A boundary-defaulted parameter emits its normalised
                  local once the DEFAULT has been passed. */
               const char * szAlias = hb_csParamAliasLookup( szLocal );
               fprintf( yyc, "%s", szAlias ? szAlias : szLocal );
            }
            else
            {
               /* Last-resort: a bare name that didn't resolve as a
                  local/static/memvar. Ask the defines map whether it
                  belongs to a per-source Const class (generated by
                  gendefines.py) and qualify the reference if so.
                  Use the canonical name from the map (not the source
                  spelling) so case-collision buckets — e.g. fixed.ch
                  defines `FixedName` (3) and fixedarr.ch defines
                  `FIXEDNAME` (1) — resolve to the right C# member. */
               const char * szDefCanon = NULL;
               const char * szDefClass = hb_defineMapLookupCanon(
                  szVarName, &szDefCanon );
               if( szDefClass )
                  fprintf( yyc, "%s.%s", szDefClass,
                           szDefCanon ? szDefCanon : szVarName );
               else
                  fprintf( yyc, "%s", szVarName );
            }
         }
         break;

      case HB_ET_FUNREF:
         /* Harbour's `@FuncName()` — a first-class function reference
            used in dispatch tables, hash values, LOCAL assignments.
            C# won't convert a method group to `dynamic` directly, so
            we route through HbRuntime.FuncPtr which reflects on
            Program and returns a cached `Func<dynamic[], dynamic>`.
            The delegate handles arity mismatch and default values at
            call time — caller invokes via dynamic dispatch or
            HbRuntime.EVAL and the args-splat lambda takes care of
            the rest. A STATIC function of this file goes by its mangled
            name, `<FileBase>_<Name>`, as a call to it does — the plain
            name found nothing (family 10: hb_threadStart( @Worker() )
            on a file-static Worker). A function the program defines is
            named through nameof(), in its declared spelling, so the C#
            compiler refuses a reference to one that is not there, where
            the name in a string failed only when the line ran. */
         if( pExpr->value.asSymbol.name )
         {
            char szMangled[ 256 ];
            const char * szName = pExpr->value.asSymbol.name;
            if( hb_csIsFileStaticFunc( szName ) )
               fprintf( yyc, "%s(nameof(%s))", hb_csRuntime( "FuncPtr" ),
                        hb_csMangleStaticFunc( szName, szMangled, sizeof( szMangled ) ) );
            else if( s_pRefTab && hb_refTabIsDefinedFunc( s_pRefTab, szName ) &&
                     hb_refTabFuncCanon( s_pRefTab, szName ) )
               fprintf( yyc, "%s(nameof(%s))", hb_csRuntime( "FuncPtr" ),
                        hb_refTabFuncCanon( s_pRefTab, szName ) );
            else if( hb_csHbxCanon( szName ) )
            {
               /* a function of the runtime or of a contrib library
                  (`@Val()`, `@sqlite3_bind_text()`): a static method of
                  HbRuntime or of the library's class, which FuncPtr()
                  is told, since it looks in the program otherwise */
               const char * szCanon = hb_csHbxCanon( szName );
               const char * szLib = hb_hbxCanonLibrary( szCanon );
               char szClass[ 64 ];
               if( szLib )
                  hb_csLibraryClass( szLib, szClass, sizeof( szClass ) );
               else
                  hb_strncpy( szClass, "HbRuntime", sizeof( szClass ) - 1 );
               fprintf( yyc, "%s(typeof(%s), nameof(%s.%s))", hb_csRuntime( "FuncPtr" ),
                        szClass, szClass, szCanon );
            }
            else
               fprintf( yyc, "%s(\"%s\")", hb_csRuntime( "FuncPtr" ),
                        hb_csMangleStaticFunc( szName, szMangled, sizeof( szMangled ) ) );
         }
         else
            fprintf( yyc, "%s(\"\")", hb_csRuntime( "FuncPtr" ) );
         break;

      case HB_ET_REFERENCE:
         fprintf( yyc, "ref " );
         hb_csEmitExpr( pExpr->value.asReference, yyc, HB_TRUE );
         break;

      case HB_ET_FUNCALL:
         {
            const char * szName = NULL;
            const char * szCanon = NULL;
            if( pExpr->value.asFunCall.pFunName &&
                pExpr->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME )
               szName = pExpr->value.asFunCall.pFunName->value.asSymbol.name;

            /* Canonicalise casing via harbour.hbx (if loaded). Runs
               before everything else so szName reflects the canonical
               spelling from here on. hb_csHbxCanon returns NULL for user
               identifiers (locals, file STATICs, etc.) — and for a
               contrib library's name the program defines itself — so
               they pass through unchanged. */
            if( szName )
            {
               szCanon = hb_csHbxCanon( szName );
               if( szCanon )
                  szName = szCanon;
            }

            /* hb_AParams() inside a spread-receiving function body is
               literally the `hbva` array we already bound at the top
               of the C# function. Short-circuit to that instead of
               routing through HbRuntime, which has no such array to
               return. */
            if( szName && hb_stricmp( szName, "HB_APARAMS" ) == 0 )
            {
               /* a new array each call, as Harbour's */
               fprintf( yyc, "new List<dynamic>(hbva)" );
               break;
            }
            /* PCount() in the same position is that array's length.
               HbRuntime.PCount() is a stub returning 0 — C# has no
               caller argument count — so outside a widened function
               a PCount() test is dead, and inside one it used to be
               too: PlatformDebug's ten-slot ladder never ran. */
            if( szName && s_fCurrentSpread &&
                hb_stricmp( szName, "PCOUNT" ) == 0 )
            {
               fprintf( yyc, "hbva.Length" );
               break;
            }

            /* ORM construction — ConstructORMTable(XxxDef(...), ...)
               with a mapped def class emits as
               `new <CanonClass>(<original args>)`: the generated
               strongly-typed model (gen-fieldtypes.py --emit-models)
               replaces the dynamic Table metaclass, and the def-array
               argument still reaches the OrmTable base ctor so runtime
               metadata is unchanged. Canonical class casing comes from
               the map (a source-side `PluDef()` site must construct
               the generated `PLUDef`). Unmapped/indirect first args
               fall through to the plain call. */
            if( szName && hb_stricmp( szName, "ConstructORMTable" ) == 0 )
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
                  const char * szModel = hb_fieldTypesModelOf(
                     pFirst->value.asFunCall.pFunName->value.asSymbol.name );
                  if( szModel )
                  {
                     fprintf( yyc, "new %s(", szModel );
                     hb_csEmitCallArgs( szName, pParms, yyc );
                     fprintf( yyc, ")" );
                     break;
                  }
               }
            }

            if( szName )
            {
               /* Intra-file STATIC call: resolve to the file-mangled
                  name. Checked before hb_csFuncMap — the stdlib table
                  won't have the file-prefixed form and would otherwise
                  pass the bare name straight through. */
               if( hb_csIsFileStaticFunc( szName ) )
               {
                  char szMangledBuf[ 256 ];
                  fprintf( yyc, "%s", hb_csMangleStaticFunc( szName,
                                         szMangledBuf, sizeof( szMangledBuf ) ) );
               }
               else if( szCanon )
               {
                  /* A name an .hbx lists, in its canonical spelling. A
                     core Harbour name (include/*.hbx) is HbRuntime's,
                     bare unless something nearer would take it
                     (hb_csRuntime); a contrib library's name goes to that
                     library's class — `HbWin.wapi_Sleep(...)`,
                     `HbSqlit3.sqlite3_bind_int64(...)` — each library
                     its own project under src/transpiler/libraries/<lib>/
                     with its implementations and generated stubs. */
                  const char * szLib = hb_hbxCanonLibrary( szCanon );
                  if( szLib )
                  {
                     char szClass[ 64 ];
                     fprintf( yyc, "%s.%s",
                              hb_csLibraryClass( szLib, szClass, sizeof( szClass ) ),
                              szCanon );
                  }
                  else
                     fprintf( yyc, "%s", hb_csRuntime( szCanon ) );
               }
               else
               {
                  /* User function — hb_csFuncMap passes bare names
                     through unchanged, so for cross-file calls we
                     additionally collapse to the reftab's declaration-
                     site casing. Without this, a FUNCTION MyDBUseArea
                     called elsewhere as MyDBUSEAREA() emits two
                     distinct C# names and one loses to CS0103. */
                  const char * szMapped = hb_csFuncMap( szName );
                  if( szMapped == szName && s_pRefTab )
                     szMapped = hb_refTabFuncCanon( s_pRefTab, szName );
                  /* Harbour resolves `name( ... )` as a function call
                     whatever locals are in scope; C# sees the local and
                     refuses (CS0149: easipayback's `local nTax` beside
                     the tax.prg function nTax), and inside a method C#
                     binds a member of the same name first. Every free
                     function is a Program static, so qualify — the same
                     treatment a user ToString gets against
                     object.ToString. */
                  if( ! strchr( szMapped, '.' ) && ! hb_csFuncTabPrefix( szName ) &&
                      ( hb_csResolveLocal( szName ) || hb_csLocalTypeGet( szName ) ||
                        hb_csMemberShadowsFunc( szName ) ) )
                     fprintf( yyc, "Program." );
                  fprintf( yyc, "%s", szMapped );
                  /* Extra-argument calls (W0018) are the scan walk's
                     business now — hb_astCheckArity runs in -GS too. */
                  /* Flag calls that pass a bare arg where reftab
                     says the slot is ref (inconsistent `@` usage
                     across call sites — C# rejects as CS1620). */
                  hb_csWarnMissingRef( szName, pExpr->value.asFunCall.pParms );
                  /* Flag `@array` passed to a param the callee never
                     reassigns — the `@` is redundant (W0023). */
                  hb_csWarnArrayRefElided( szName, pExpr->value.asFunCall.pParms );
               }
            }
            else
               hb_csEmitExpr( pExpr->value.asFunCall.pFunName, yyc, HB_FALSE );
            fprintf( yyc, "(" );
            s_fCallArgsFunc = HB_TRUE;
            hb_csEmitCallArgs( szName, pExpr->value.asFunCall.pParms, yyc );
            fprintf( yyc, ")" );
         }
         break;

      case HB_ET_FUNNAME:
         {
            const char * szName = pExpr->value.asSymbol.name;
            const char * szCanon = hb_csHbxCanon( szName );
            if( ! szCanon && s_pRefTab )
               szCanon = hb_refTabFuncCanon( s_pRefTab, szName );
            fprintf( yyc, "%s", szCanon ? szCanon : szName );
         }
         break;

      case HB_ET_SEND:
         {
            /* The ref-shim map armed for THIS send must survive the
               receiver expression, whose own calls would otherwise
               consume it in hb_csEmitCallArgs: park it, restore it just
               before the send's arguments. */
            /* Check for ClassName():New() → new ClassName() */
            const char * szCtor = hb_csIsConstructor( pExpr );
            aSendShim = s_aRefShim;
            iSendShimBase = s_iRefShimBase;
            s_aRefShim = NULL;
            if( szCtor && s_pRefTab )
            {
               /* Harbour is case-insensitive: `EasiEReceipt():Init()`
                  names the class declared as EasieReceipt (CS0246). */
               const char * szCanon = hb_refTabClassCanonName( s_pRefTab, szCtor );
               if( szCanon )
                  szCtor = szCanon;
            }
            if( s_iEnumPairDepth > 0 && hb_csEmitEnumPairMsg( pExpr, yyc ) )
            {
               s_aRefShim = aSendShim;
               s_iRefShimBase = iSendShimBase;
               break;
            }
            if( szCtor )
            {
               /* ClassName():New() → new ClassName()
                  ClassName():New(args) / ClassName():Init(args) → new ClassName().Method(args) */
               {
                  PHB_EXPR pArgs = pExpr->value.asMessage.pParms;
                  HB_BOOL fHasArgs = hb_csSendHasArgs( pExpr );

                  if( fHasArgs && pExpr->value.asMessage.szMessage )
                  {
                     /* Cast unless the method answers the class itself
                        (hb_csCtorResultNeedsCast): an inherited or untyped
                        New()/Init() does not. */
                     char szMsgBuf[ 128 ];
                     const char * szMsg = hb_csCtorMsgName(
                        pExpr->value.asMessage.szMessage, szMsgBuf, sizeof( szMsgBuf ) );
                     {
                        /* The constructor's row lives under the class
                           (or a parent's) — a bare "New" names nothing,
                           and an unnamed gap would slide the later
                           arguments into it. A class declaring no New
                           but an Init is Harbour's "classy"
                           compatibility: HBObject's New runs Init and
                           answers the object whatever Init returned,
                           which HbRuntime.Initialised() does. As a
                           receiver (`X():New( a ):Run()`) the cast must
                           bind to the constructor call, not to the
                           chained member; the send emitter
                           parenthesises it. */
                        char szCtorKey[ 256 ];
                        const char * szKey = hb_csClassMethodKey(
                           szCtor, pExpr->value.asMessage.szMessage,
                           szCtorKey, sizeof( szCtorKey ) );
                        HB_BOOL fInit =
                           hb_stricmp( pExpr->value.asMessage.szMessage, "New" ) == 0 &&
                           ! hb_csCtorDeclares( szCtor, "New" ) &&
                           hb_csCtorDeclares( szCtor, "Init" );
                        if( fInit )
                        {
                           szKey = hb_csClassMethodKey( szCtor, "Init", szCtorKey,
                                                        sizeof( szCtorKey ) );
                           fprintf( yyc, "%s(new %s(), self => self.Init(",
                                    hb_csRuntime( "Initialised" ), szCtor );
                        }
                        else if( hb_csCtorResultNeedsCast( szCtor,
                                    pExpr->value.asMessage.szMessage ) )
                           fprintf( yyc, "(%s)new %s().%s(", szCtor, szCtor, szMsg );
                        else
                           fprintf( yyc, "new %s().%s(", szCtor, szMsg );
                        s_aRefShim = aSendShim;
                        s_iRefShimBase = iSendShimBase;
                        hb_csEmitCallArgs(
                           szKey ? szKey
                                 : hb_csMethodKeyInChain( szCtor,
                                                          pExpr->value.asMessage.szMessage,
                                                          szCtorKey, sizeof( szCtorKey ) ),
                           pArgs, yyc );
                        fprintf( yyc, fInit ? "))" : ")" );
                     }
                  }
                  else
                  {
                     /* No arguments. Any message but New is sent to the
                        new instance, and its result is the expression's:
                        `X():Init()` answers what Init() returns (a device
                        class's NIL when it cannot start), not the object
                        `X():New()` answers, and `X():Initialise()` runs
                        Initialise(). */
                     const char * szMsgIn = pExpr->value.asMessage.szMessage;
                     if( szMsgIn && hb_stricmp( szMsgIn, "New" ) != 0 )
                     {
                        char szMsgBuf[ 128 ];
                        const char * szMsg = hb_csCtorMsgName( szMsgIn, szMsgBuf,
                                                               sizeof( szMsgBuf ) );
                        if( hb_csCtorResultNeedsCast( szCtor, szMsgIn ) )
                           fprintf( yyc, "(%s)new %s().%s()", szCtor, szCtor, szMsg );
                        else
                           fprintf( yyc, "new %s().%s()", szCtor, szMsg );
                     }
                     /* `X():New()`. A class whose chain declares its own
                        New (or, classy-style, Init) still runs that body:
                        `new X()` alone would skip it, and a constructor
                        that sets members or registers itself would
                        silently not. Only the hbclass default constructor
                        — no row at all — is plain `new X()`. Init's
                        result is not New's: see HbRuntime.Initialised(). */
                     else if( hb_csCtorDeclares( szCtor, "New" ) &&
                         hb_csCtorResultNeedsCast( szCtor, "New" ) )
                        fprintf( yyc, "(%s)new %s().New()", szCtor, szCtor );
                     else if( hb_csCtorDeclares( szCtor, "New" ) )
                        fprintf( yyc, "new %s().New()", szCtor );
                     else if( hb_csCtorDeclares( szCtor, "Init" ) )
                        fprintf( yyc, "%s(new %s(), self => self.Init())",
                                 hb_csRuntime( "Initialised" ), szCtor );
                     else
                        fprintf( yyc, "new %s()", szCtor );
                  }
               }
               break;
            }
         }
         /* Dynamic member access: obj:&(nameExpr) or obj:&name.
            Detect macro pMessage BEFORE emitting the object, because
            we need to rewrite the entire expression as a runtime
            helper call: GETMEMBER(obj, name) for reads, SENDMSG for
            method calls. The SETMEMBER (write) case is intercepted
            in the HB_EO_ASSIGN path. */
         if( pExpr->value.asMessage.pMessage &&
             pExpr->value.asMessage.pMessage->ExprType == HB_ET_MACRO )
         {
            PHB_EXPR pMacro = pExpr->value.asMessage.pMessage;
            PHB_EXPR pObj   = pExpr->value.asMessage.pObject;
            HB_BOOL  fCall  = pExpr->value.asMessage.pParms != NULL;

            fprintf( yyc, "%s(", hb_csRuntime( fCall ? "SENDMSG" : "GETMEMBER" ) );
            /* Object argument */
            if( pObj )
            {
               if( pObj->ExprType == HB_ET_VARIABLE &&
                   hb_stricmp( pObj->value.asSymbol.name, "Self" ) == 0 )
                  fprintf( yyc, "this" );
               else
                  hb_csEmitExpr( pObj, yyc, HB_FALSE );
            }
            else if( s_pWithObject )
               hb_csEmitExpr( s_pWithObject, yyc, HB_FALSE );
            /* Member name argument */
            fprintf( yyc, ", " );
            if( pMacro->value.asMacro.pExprList )
               hb_csEmitExpr( pMacro->value.asMacro.pExprList, yyc, HB_FALSE );
            else if( pMacro->value.asMacro.szMacro )
            {
               /* The parser uppercases bare macro identifiers (`&name`
                  stores "NAME"). Resolve against the current function's
                  locals so the canonical casing is used — C# is
                  case-sensitive. */
               const char * szResolved =
                  hb_csResolveLocal( pMacro->value.asMacro.szMacro );
               fprintf( yyc, "%s",
                        szResolved ? szResolved : pMacro->value.asMacro.szMacro );
            }
            /* Method arguments if call */
            if( fCall )
            {
               PHB_EXPR pArgs = pExpr->value.asMessage.pParms;
               PHB_EXPR pItem = ( pArgs &&
                  ( pArgs->ExprType == HB_ET_ARGLIST ||
                    pArgs->ExprType == HB_ET_LIST ) )
                  ? pArgs->value.asList.pExprList : pArgs;
               while( pItem )
               {
                  if( pItem->ExprType != HB_ET_NONE )
                  {
                     fprintf( yyc, ", " );
                     hb_csEmitExpr( pItem, yyc, HB_FALSE );
                  }
                  pItem = pItem->pNext;
               }
            }
            fprintf( yyc, ")" );
            break;
         }
         /* `x:className` — Harbour answers it for every value
            (hb_objGetClsName: an object with its class, anything else
            with its type, "CHARACTER", "DATE" ...), so it goes to
            HbRuntime.CLASSNAME as `f:exec` goes to Eval below. The
            extension method on `object` it used to reach answered a
            scalar with its .NET type name, and never reached a dynamic
            receiver: the DLR cannot see extension methods, so
            trace.prg's `x:classname()` threw. `::Super:className`
            passes the HbSuperRef that `this.Super()` makes, so it still
            answers with the parent class (C#'s GetType() gives the
            runtime type even through a base-class cast). */
         if( pExpr->value.asMessage.szMessage &&
             hb_stricmp( pExpr->value.asMessage.szMessage, "className" ) == 0 )
         {
            fprintf( yyc, "%s(", hb_csRuntime( "CLASSNAME" ) );
            if( pExpr->value.asMessage.pObject )
            {
               if( pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
                   hb_stricmp( pExpr->value.asMessage.pObject->value.asSymbol.name, "Self" ) == 0 )
                  fprintf( yyc, "this" );
               else
                  hb_csEmitExpr( pExpr->value.asMessage.pObject, yyc, HB_FALSE );
            }
            else if( s_pWithObject )
               hb_csEmitExpr( s_pWithObject, yyc, HB_FALSE );
            fprintf( yyc, ")" );
            break;
         }
         /* `::Super:Method(args)` — calling a parent-class method via
            Harbour's inheritance Super keyword. Emit as C# `base.Method(args)`.
            Detected by an inner SEND chain: outer pObject is SEND with
            pObject=Self and szMessage=Super. */
         if( pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_SEND &&
             pExpr->value.asMessage.pObject->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
             hb_stricmp( pExpr->value.asMessage.pObject->value.asMessage.pObject->value.asSymbol.name, "Self" ) == 0 &&
             pExpr->value.asMessage.pObject->value.asMessage.szMessage &&
             hb_stricmp( pExpr->value.asMessage.pObject->value.asMessage.szMessage, "Super" ) == 0 &&
             pExpr->value.asMessage.szMessage )
         {
            fprintf( yyc, "base.%s", pExpr->value.asMessage.szMessage );
            if( pExpr->value.asMessage.pParms )
            {
               /* The parent's row (or its parent's) names the slots, so
                  a gap in `::Super:New(a, , .t.)` emits as a named
                  argument instead of sliding `.t.` one slot left. */
               char szSuperKey[ 256 ];
               const char * szParent = ( s_pRefTab && s_szCurrentClass[ 0 ] )
                  ? hb_refTabClassParent( s_pRefTab, s_szCurrentClass ) : NULL;
               fprintf( yyc, "(" );
               s_aRefShim = aSendShim;
               s_iRefShimBase = iSendShimBase;
               s_fBaseCallArgs = HB_TRUE;
               hb_csEmitCallArgs(
                  szParent ? hb_csMethodKeyInChain( szParent,
                                                    pExpr->value.asMessage.szMessage,
                                                    szSuperKey, sizeof( szSuperKey ) )
                           : "",
                  pExpr->value.asMessage.pParms, yyc );
               s_fBaseCallArgs = HB_FALSE;
               fprintf( yyc, ")" );
            }
            break;
         }
         /* `f:exec(args)` — Harbour's invocation syntax for a function
            pointer (Symbol class method, taken via @FuncName()). C#'s
            FuncPtr() returns Func<dynamic[],dynamic>, which has no
            member called `exec`; emitting this as `f.exec(args)` fails
            at the dynamic binder. Route through HbRuntime.Eval instead,
            which already covers Func<dynamic[],dynamic>, plain Delegate
            (via DynamicInvoke), and codeblocks. Symbol:exec lives in
            Harbour's runtime stdlib and is never user-overridden in
            our codebase. */
         if( pExpr->value.asMessage.szMessage &&
             hb_stricmp( pExpr->value.asMessage.szMessage, "exec" ) == 0 &&
             pExpr->value.asMessage.pObject &&
             pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
             hb_csFuncModel( hb_csArgVarType(
                pExpr->value.asMessage.pObject->value.asSymbol.name ) ) )
         {
            /* a pointer declared `AS FUNCTION Model` is a delegate: called
               as the model is, its arguments as a call to the model takes
               them, and every parameter given (a delegate has no
               optional ones) */
            const char * szModel = hb_csFuncModel( hb_csArgVarType(
               pExpr->value.asMessage.pObject->value.asSymbol.name ) );
            char szModelBuf[ 160 ];
            int nParams, nGiven = 0, iPos = 0;
            PHB_EXPR pArgs = pExpr->value.asMessage.pParms;
            PHB_EXPR pItem = ( pArgs && ( pArgs->ExprType == HB_ET_ARGLIST ||
                                          pArgs->ExprType == HB_ET_LIST ) )
                             ? pArgs->value.asList.pExprList : pArgs;
            hb_strncpy( szModelBuf, szModel, sizeof( szModelBuf ) - 1 );
            nParams = hb_refTabParamCount( s_pRefTab, szModelBuf );
            for( ; pItem; pItem = pItem->pNext, iPos++ )
               if( pItem->ExprType != HB_ET_NONE )
                  nGiven = iPos + 1;
            hb_csEmitExpr( pExpr->value.asMessage.pObject, yyc, HB_FALSE );
            fprintf( yyc, "(" );
            if( nGiven )
               hb_csEmitCallArgs( szModelBuf, pArgs, yyc );
            for( iPos = nGiven; iPos < nParams; iPos++ )
               fprintf( yyc, "%sdefault", iPos ? ", " : "" );
            fprintf( yyc, ")" );
            break;
         }
         if( pExpr->value.asMessage.szMessage &&
             hb_stricmp( pExpr->value.asMessage.szMessage, "exec" ) == 0 )
         {
            fprintf( yyc, "%s(", hb_csRuntime( "Eval" ) );
            if( pExpr->value.asMessage.pObject )
            {
               if( pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
                   hb_stricmp( pExpr->value.asMessage.pObject->value.asSymbol.name, "Self" ) == 0 )
                  fprintf( yyc, "this" );
               else
                  hb_csEmitExpr( pExpr->value.asMessage.pObject, yyc, HB_FALSE );
            }
            else if( s_pWithObject )
               hb_csEmitExpr( s_pWithObject, yyc, HB_FALSE );
            if( pExpr->value.asMessage.pParms )
            {
               PHB_EXPR pArgs = pExpr->value.asMessage.pParms;
               PHB_EXPR pItem = ( pArgs->ExprType == HB_ET_ARGLIST ||
                                  pArgs->ExprType == HB_ET_LIST )
                                ? pArgs->value.asList.pExprList : pArgs;
               while( pItem )
               {
                  if( pItem->ExprType != HB_ET_NONE )
                  {
                     fprintf( yyc, ", " );
                     hb_csEmitExpr( pItem, yyc, HB_FALSE );
                  }
                  pItem = pItem->pNext;
               }
            }
            fprintf( yyc, ")" );
            break;
         }
         {
            /* Resolve the method row before emitting anything: it gives
               the DECLARED spelling of the member — Harbour is
               case-insensitive, C# is not (`oTx:lSaleCdSLtyOnline`
               against `VAR lSaleCdSLtyOnLine`) — and it tells whether a
               member the receiver's static class lacks is declared on a
               subclass of it (`oLine:nFixedNo` read through a
               PrintableTranLine holding an FcnTranLine, a downcast
               Harbour never spells), in which case the access goes
               through (dynamic) as an undeclared Self member does. So
               does a member nothing declares on a receiver of a dynamic
               class (hb_csClassIsDynamic), which its bag may hold.
               Otherwise a member no class in the chain or below declares
               stays a static access, so a real typo is still a C# error. */
            char szKeyBuf[ 256 ];
            const char * szMsgIn = pExpr->value.asMessage.szMessage;
            const char * szKey = szMsgIn
               ? hb_csSendRefKey( pExpr->value.asMessage.pObject, szMsgIn,
                                  szKeyBuf, sizeof( szKeyBuf ) )
               : NULL;
            const char * szRecvClass = s_szSendRecvClass;
            const char * szMsgOut = szMsgIn;
            HB_BOOL fViaDynamic = HB_FALSE;
            HB_BOOL fElemDynamic = HB_FALSE;  /* an element reaching a subclass's member */
            HB_BOOL fMethodRow  = HB_FALSE;
            HB_BOOL fDataRow    = HB_FALSE;
            HB_BOOL fBareMember = HB_FALSE;   /* Self:member written without this. */
            if( szRecvClass && s_pRefTab && szMsgIn &&
                ! hb_csIsBuiltinObjMsg( szMsgIn ) )
            {
               char szRowBuf[ 256 ];
               const char * szRow = hb_csClassMethodKey( szRecvClass, szMsgIn,
                                                         szRowBuf, sizeof( szRowBuf ) );
               if( szRow )
               {
                  /* the row's spelling: after `Class__` for a method,
                     after `Class::` for a typed VAR */
                  const char * szCanon = hb_refTabFuncCanon( s_pRefTab, szRow );
                  const char * szSep = strstr( szCanon, "::" );
                  const char * szTail = szSep ? strstr( szSep + 2, "__" ) : NULL;
                  const char * szNext;
                  while( szTail && ( szNext = strstr( szTail + 2, "__" ) ) != NULL )
                     szTail = szNext;
                  if( szTail && szTail[ 2 ] )
                     szMsgOut = szTail + 2;
                  else if( szSep && szSep[ 2 ] )
                     szMsgOut = szSep + 2;
                  fMethodRow = szTail != NULL;   /* `Class__` tail: a method row */
                  fDataRow   = szTail == NULL;   /* `Class::member`: a field or property */
               }
               else if( pExpr->value.asMessage.pObject &&
                        ! hb_csIsDeclaredMember( szRecvClass, szMsgIn ) &&
                        ( hb_refTabMemberOnSubclass( s_pRefTab, szRecvClass,
                                                     szMsgIn ) ||
                          hb_csClassIsDynamic( szRecvClass ) ) )
               {
                  /* An element of a declared array is `dynamic` in C# (its
                     List<dynamic> slot), so it reaches such a member as it
                     stands, as a receiver of unknown class does, the
                     parentheses settled the same way: a cast would add
                     nothing (`((dynamic)aBuffer[i]).nFlags`) */
                  if( hb_csElemClass( pExpr->value.asMessage.pObject ) )
                  {
                     int iKind = hb_refTabMemberNameKind( s_pRefTab, szMsgIn );
                     fElemDynamic = HB_TRUE;
                     if( iKind == 1 )
                        fMethodRow = HB_TRUE;
                     else if( iKind == 2 )
                        fDataRow = HB_TRUE;
                  }
                  else
                     fViaDynamic = HB_TRUE;
               }
            }
            else if( ! szRecvClass && s_pRefTab && szMsgIn &&
                     pExpr->value.asMessage.pObject &&
                     ! hb_csIsBuiltinObjMsg( szMsgIn ) )
            {
               /* Receiver of unknown class — `dynamic` in C#, where the
                  DLR reads `d.Name` as a field or property: a method
                  sent bare throws at runtime, and so do `()` on a
                  property. If the name is a method on every class
                  declaring it, or a member on every one, the reftab
                  settles the parentheses; a name that is both somewhere
                  stays as written. */
               int iKind = hb_refTabMemberNameKind( s_pRefTab, szMsgIn );
               if( iKind == 1 )
                  fMethodRow = HB_TRUE;
               else if( iKind == 2 )
                  fDataRow = HB_TRUE;
            }

            if( pExpr->value.asMessage.pObject )
            {
               /* Self:member → this.member, with two exceptions:
                  - a CLASS VAR (static) must be Class.member (CS0176);
                  - a member not declared in the class or any ancestor is
                    routed through `((dynamic)this)`. On a dynamic class
                    that reaches the dictionary-backed member; on a plain
                    class it's a name Harbour resolves at runtime (e.g. a
                    COM event-sink handler whose method was never
                    implemented). Either way it compiles and dispatches —
                    or throws — at runtime instead of failing CS1061. */
               if( pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
                   hb_stricmp( pExpr->value.asMessage.pObject->value.asSymbol.name, "Self" ) == 0 )
               {
                  if( szMsgIn && hb_csIsClassVar( s_szCurrentClass, szMsgIn ) )
                     fprintf( yyc, "%s", s_szCurrentClass );
                  else if( szMsgIn &&
                           ! hb_csIsBuiltinObjMsg( szMsgIn ) &&
                           ! hb_csIsDeclaredMember( s_szCurrentClass, szMsgIn ) )
                     fprintf( yyc, "((dynamic)this)" );
                  /* a declared member, not a built-in object message (an
                     extension method, which needs its receiver), whose
                     name nothing else in scope takes: written bare */
                  else if( szMsgIn && szMsgOut &&
                           ! hb_csIsBuiltinObjMsg( szMsgIn ) &&
                           hb_stricmp( szMsgIn, "Super" ) != 0 &&
                           ! hb_csMemberNeedsThis( szMsgOut ) )
                     fBareMember = HB_TRUE;
                  else
                     fprintf( yyc, "this" );
               }
               else
               {
                  /* `X():New( a ):Run()` — the constructor call emits as
                     `(X)new X().New( a )`; as a receiver the cast must
                     bind to it, not to the chained member. */
                  const char * szRecvCtor = fViaDynamic ? NULL
                     : hb_csIsConstructor( pExpr->value.asMessage.pObject );
                  HB_BOOL fCtorRecv = szRecvCtor != NULL &&
                     hb_csCtorEmitsCast( pExpr->value.asMessage.pObject, szRecvCtor );
                  /* an element of a declared array whose storage is
                     List<dynamic> (a dynamic class, an ORM model) is cast
                     to its class, so the send is checked when C# builds;
                     an element of a List<X> is an X already */
                  const char * szElemCls = ( fViaDynamic || fElemDynamic ) ? NULL
                     : hb_csElemClass( pExpr->value.asMessage.pObject );
                  if( szElemCls &&
                      hb_astIsTypedList( hb_csExprHbType(
                         pExpr->value.asMessage.pObject->value.asList.pExprList ) ) )
                     szElemCls = NULL;
                  if( fViaDynamic )
                     fprintf( yyc, "((dynamic)" );
                  else if( szElemCls )
                     fprintf( yyc, "((%s)", szElemCls );
                  else if( fCtorRecv )
                     fprintf( yyc, "(" );
                  hb_csEmitExpr( pExpr->value.asMessage.pObject, yyc, HB_TRUE );
                  if( fViaDynamic || fCtorRecv || szElemCls )
                     fprintf( yyc, ")" );
               }
            }
            else if( s_pWithObject )
            {
               /* No explicit object — use WITH OBJECT expression directly */
               hb_csEmitExpr( s_pWithObject, yyc, HB_TRUE );
            }
            if( szMsgOut )
               fprintf( yyc, fBareMember ? "%s" : ".%s", szMsgOut );
            else if( pExpr->value.asMessage.pMessage )
            {
               fprintf( yyc, "." );
               hb_csEmitExpr( pExpr->value.asMessage.pMessage, yyc, HB_FALSE );
            }
            if( pExpr->value.asMessage.pParms &&
                ! ( fDataRow && ! hb_csSendHasArgs( pExpr ) ) )
            {
               /* (`o:Len()` on a property — a parameterless MESSAGE
                  alias — drops its empty parentheses) */
               fprintf( yyc, "(" );
               s_aRefShim = aSendShim;
               s_iRefShimBase = iSendShimBase;
               if( szKey && ! szKey[ 0 ] && szMsgIn && s_pRefTab )
               {
                  HB_SIZE nOwn = strlen( s_szCurrentClass );
                  s_szGapNameKey = hb_refTabUniformMethodKey( s_pRefTab, szMsgIn );
                  s_fGapOwnMethod = s_szGapNameKey && nOwn > 0 &&
                     hb_strnicmp( s_szGapNameKey, s_szCurrentClass, nOwn ) == 0 &&
                     s_szGapNameKey[ nOwn ] == ':' && s_szGapNameKey[ nOwn + 1 ] == ':';
               }
               hb_csEmitCallArgs( szKey, pExpr->value.asMessage.pParms, yyc );
               fprintf( yyc, ")" );
            }
            else if( szMsgIn && hb_stricmp( szMsgIn, "Super" ) == 0 )
            {
               /* Harbour: `obj:Super` — the bare (no parens) form of a
                  built-in OO helper. In C# it resolves to an extension
                  method on `object` (HbObjectExtensions), which needs
                  parens to invoke. Without this the emit would be a
                  property access that doesn't exist. */
               fprintf( yyc, "()" );
            }
            else if( fMethodRow )
            {
               /* `oQueue:Len` — a method sent without parentheses is
                  still a call in Harbour; C# needs the parentheses (an
                  ACCESS is a property and has no method row). */
               fprintf( yyc, "()" );
            }
         }
         break;

      case HB_ET_ARRAYAT:
         {
            /* a record's field (plan C12): `aRow[ FLD_LEN ]` on a record,
               the subscript a literal or a #define, is the field itself,
               `aRow.iLen`; any other subscript goes through the record's
               indexer below, as an array's does */
            const char * szRec = hb_csExprHbType( pExpr->value.asList.pExprList );
            if( hb_csIsRecordType( szRec ) )
            {
               long l = hb_astConstIndex( pExpr->value.asList.pIndex );
               const HB_REFPARAM * pP = l > 0 ?
                  hb_refTabParam( s_pRefTab, szRec, ( int ) l - 1 ) : NULL;
               if( pP && pP->szName && pP->szName[ 0 ] )
               {
                  hb_csEmitExpr( pExpr->value.asList.pExprList, yyc, HB_TRUE );
                  fprintf( yyc, ".%s", pP->szName );
                  break;
               }
            }
            /* a shape's key: `hcFlags[ "FullScreen" ]` is the field,
               `hcFlags.FullScreen`; a key that is not a string literal
               goes through the shape's indexer below, as a hash's does */
            if( hb_csIsShapeType( szRec ) )
            {
               int iPos = hb_astShapeIndexPos( s_pRefTab, szRec, pExpr->value.asList.pIndex );
               const HB_REFPARAM * pP = iPos ? hb_refTabParam( s_pRefTab, szRec, iPos - 1 ) : NULL;
               if( pP && pP->szName && pP->szName[ 0 ] )
               {
                  hb_csEmitExpr( pExpr->value.asList.pExprList, yyc, HB_TRUE );
                  fprintf( yyc, ".%s", hb_csShapeKeyName( pP->szName ) );
                  break;
               }
            }
         }
         hb_csEmitExpr( pExpr->value.asList.pExprList, yyc, HB_TRUE );
         {
            /* Decide hash-vs-array. Hash if any of:
                 - the index is a string literal or a string-typed
                   expression (e.g. `Str(N)`)
                 - the index is a `c<X>` / `sc<X>`-prefixed variable
                   (resolves to STRING via the type registry / Hungarian)
                 - the indexed expression resolves to HASH via the
                   type registry (locals, file-statics, params) or via
                   Hungarian on a `h<X>` / `sh<X>` name (variable or
                   message).
               OrderedDictionary<string, dynamic> accepts any string key; the
               array branch wraps in `(int)(...) - 1` which is wrong
               for hashes and produces CS errors at runtime indices. */
            HB_BOOL fHash = HB_FALSE;
            HB_BOOL fLongKey = HB_FALSE;   /* the hash is HASHN */
            PHB_EXPR pIdx = pExpr->value.asList.pIndex;
            PHB_EXPR pLhs = pExpr->value.asList.pExprList;
            if( pIdx && pIdx->ExprType == HB_ET_STRING )
               fHash = HB_TRUE;
            if( ! fHash && pIdx )
            {
               /* For a bare variable index we need its declared/inferred
                  type. hb_astInferType( NULL, pIdx ) sees no name (only
                  the expression) and falls through to USUAL — pass the
                  variable's own name so its `c`/`sc` prefix is honored,
                  and prefer the type registry which captures explicit
                  type seeding from declarations. */
               const char * szT = NULL;
               if( pIdx->ExprType == HB_ET_VARIABLE )
                  szT = hb_csArgVarType( pIdx->value.asSymbol.name );
               if( ! szT )
                  szT = hb_astInferType(
                     pIdx->ExprType == HB_ET_VARIABLE
                        ? pIdx->value.asSymbol.name : NULL,
                     pIdx );
               if( szT && hb_stricmp( szT, "STRING" ) == 0 )
                  fHash = HB_TRUE;
            }
            /* a typed hash wherever it is held — a record's field, an
               element, a call's result — says what it is (hb_csExprHbType);
               the name-based decision below is for the rest */
            if( ! fHash && pLhs )
            {
               const char * szLhsT = hb_csExprHbType( pLhs );
               if( hb_astHashKeyKind( szLhsT ) )
               {
                  fHash = HB_TRUE;
                  fLongKey = hb_astHashKeyKind( szLhsT ) == 'N';
               }
            }
            if( ! fHash && pLhs )
            {
               const char * szLhsName = NULL;
               if( pLhs->ExprType == HB_ET_VARIABLE ||
                   pLhs->ExprType == HB_ET_VARREF )
                  szLhsName = pLhs->value.asSymbol.name;
               else if( pLhs->ExprType == HB_ET_SEND )
                  szLhsName = pLhs->value.asMessage.szMessage;
               else if( pLhs->ExprType == HB_ET_ALIASVAR &&
                        pLhs->value.asAlias.pVar &&
                        pLhs->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
                  /* Harbour parses an unqualified file-static reference
                     inside a function body as `MEMVAR->name` (see
                     gencsharp HB_ET_ALIASVAR handler). The inner pVar
                     carries the real name, which the file-static and
                     Hungarian-prefix lookups can still resolve. */
                  szLhsName = pLhs->value.asAlias.pVar->value.asSymbol.name;
               if( szLhsName )
               {
                  const char * szT = hb_csArgVarType( szLhsName );
                  if( ! szT )
                     szT = hb_astInferType( szLhsName, NULL );
                  if( hb_astIsHashFamily( szT ) )
                  {
                     fHash = HB_TRUE;
                     fLongKey = hb_astHashKeyKind( szT ) == 'N';
                  }
               }
            }
            if( fHash && fLongKey && pIdx &&
                ! ( pIdx->ExprType == HB_ET_NUMERIC &&
                    pIdx->value.asNum.NumType == HB_ET_LONG ) &&
                ! ( pIdx->ExprType == HB_ET_VARIABLE &&
                    hb_csLocalTypeGet( pIdx->value.asSymbol.name ) &&
                    hb_stricmp( hb_csLocalTypeGet( pIdx->value.asSymbol.name ),
                                "INTEGER" ) == 0 ) )
            {
               /* a numeric-keyed hash is keyed by long; C# has no
                  implicit decimal -> long, so the key is cast */
               fprintf( yyc, "[(long)(" );
               hb_csEmitExpr( pIdx, yyc, HB_FALSE );
               fprintf( yyc, ")]" );
            }
            else if( fHash )
            {
               fprintf( yyc, "[" );
               hb_csEmitExpr( pIdx, yyc, HB_FALSE );
               fprintf( yyc, "]" );
            }
            /* An array's 1-based subscript goes through HbRuntime's
               I(), which answers the List's 0-based int and throws on
               an index below 1 or with a fraction. A literal keeps its
               source value (`aCSV[I(19)]` for the .prg's `aCSV[19]`). */
            else if( pIdx &&
                     pIdx->ExprType == HB_ET_NUMERIC &&
                     pIdx->value.asNum.NumType == HB_ET_LONG )
            {
               fprintf( yyc, "[%s(%" HB_PF64 "d)]", hb_csRuntime( "I" ),
                        pIdx->value.asNum.val.l );
            }
            else
            {
               fprintf( yyc, "[%s(", hb_csRuntime( "I" ) );
               hb_csEmitExpr( pIdx, yyc, HB_FALSE );
               fprintf( yyc, ")]" );
            }
         }
         break;

      case HB_ET_ARRAY:
         {
            PHB_EXPR pItem;
            const char * szExpect = s_szLiteralHbType;
            const char * szElem = szExpect ? hb_astArrayElemType( szExpect ) : NULL;
            HB_BOOL fComplex = HB_FALSE;
            int iInd = s_iExprIndent;
            s_szLiteralHbType = NULL;
            pItem = pExpr->value.asList.pExprList;
            /* `{ ... }` — array of all the enclosing variadic's args.
               Its lone child is the `...` spread (an empty,
               reference-flagged ARGLIST). Emit the vararg array `hbva`
               itself; wrapping it in a one-element `new dynamic[] {
               hbva }` would make every `aArgs[i]` index the wrong
               level. */
            if( pItem && ! pItem->pNext &&
                pItem->ExprType == HB_ET_ARGLIST &&
                pItem->value.asList.reference &&
                ! pItem->value.asList.pExprList )
            {
               fprintf( yyc, "new List<dynamic>(hbva)" );
               break;
            }
            /* An element that is itself a literal (an array, a hash, a
               record's row) puts the literal over several lines, one
               element per line, as a hash with such values goes
               (HB_ET_HASH): a table's 155 rows were one line of 12 KB. A
               literal of scalars stays inline whatever its length. The
               column is s_iExprIndent where a declaration set it (a file
               static's initialiser), else that of the line it opens on:
               braces at its level, elements one deeper. */
            for( ; pItem; pItem = pItem->pNext )
               if( pItem->ExprType == HB_ET_ARRAY || pItem->ExprType == HB_ET_HASH )
                  fComplex = HB_TRUE;
            if( ! fComplex )
               iInd = 0;
            else if( iInd <= 0 )
               iInd = hb_csLiteralColumn();
            pItem = pExpr->value.asList.pExprList;
            /* a record's literal (plan C12): its constructor, each argument
               under its field's type; over several lines the arguments
               stand one per line and `)` closes on the last */
            if( hb_csIsRecordType( szExpect ) )
            {
               fprintf( yyc, "new %s(%s", hb_csTypeMap( szExpect ), iInd ? "\n" : "" );
               hb_csEmitLiteralItems( pItem, yyc, szExpect, NULL, iInd );
               fprintf( yyc, ")" );
               break;
            }
            /* a declared array's literal is a C# array when FIXED, a
               List<string> when a typed list, each element under the
               element type (a record's literal is its constructor); any
               other a List<dynamic> */
            if( ! pItem )
            {
               /* an empty literal: the type's empty instance */
               if( szElem && hb_astIsFixedType( szExpect ) )
                  fprintf( yyc, "System.Array.Empty<%s>()", hb_csTypeMap( szElem ) );
               else if( hb_astIsTypedList( szExpect ) || hb_astTypeParamOf( szExpect ) )
                  fprintf( yyc, "new %s()", hb_csTypeMap( szExpect ) );
               else
                  fprintf( yyc, "new List<dynamic>()" );
               break;
            }
            if( szElem && ( hb_astIsFixedType( szExpect ) || hb_astIsTypedList( szExpect ) ||
                            hb_astTypeParamOf( szExpect ) ) )
               fprintf( yyc, "new %s", hb_csTypeMap( szExpect ) );
            else
               fprintf( yyc, "new List<dynamic>" );
            if( iInd )
            {
               fprintf( yyc, "\n%*s{\n", iInd - 4, "" );
               hb_csEmitLiteralItems( pItem, yyc, NULL, szElem, iInd );
               fprintf( yyc, "\n%*s}", iInd - 4, "" );
            }
            else
            {
               fprintf( yyc, " { " );
               hb_csEmitLiteralItems( pItem, yyc, NULL, szElem, 0 );
               fprintf( yyc, " }" );
            }
         }
         break;

      case HB_ET_HASH:
         {
            PHB_EXPR pItem;
            HB_BOOL fComplex = HB_FALSE;
            int    iPairs = 0;
            int    iInd = s_iExprIndent;
            const int iEntryInd = s_iExprIndent;   /* put back on the way out */
            /* a typed hash's literal (`AS HASH OF RECORD X := { … }`): the
               dictionary of the declared key and value types, each value
               under the value type (a record's constructor) */
            const char * szExpect = s_szLiteralHbType;
            const char * szValType = hb_astHashValueType( szExpect );
            const char * szValCs = szValType ? hb_csTypeMap( szValType ) : "dynamic";
            s_szLiteralHbType = NULL;
            /* a shape's literal: the class with each key's field set, one
               to a line, each value under its key's type; `{ => }` is the
               shape with nothing set */
            if( hb_csIsShapeType( szExpect ) )
            {
               if( ! pExpr->value.asList.pExprList )
               {
                  fprintf( yyc, "new %s()", hb_csTypeMap( szExpect ) );
                  break;
               }
               if( iInd <= 0 )
                  iInd = hb_csLiteralColumn();
               fprintf( yyc, "new %s\n%*s{\n", hb_csTypeMap( szExpect ), iInd - 4, "" );
               s_iExprIndent = iInd + 4;
               for( pItem = pExpr->value.asList.pExprList; pItem && pItem->pNext; )
               {
                  int iPos = hb_astShapeIndexPos( s_pRefTab, szExpect, pItem );
                  const HB_REFPARAM * pP = iPos ? hb_refTabParam( s_pRefTab, szExpect, iPos - 1 ) : NULL;
                  fprintf( yyc, "%*s", iInd, "" );
                  if( pP && pP->szName )
                     fprintf( yyc, "%s = ", hb_csShapeKeyName( pP->szName ) );
                  else
                  {
                     /* a key the shape has not (W0041): written as it
                        stands, for the C# compiler to refuse too */
                     fprintf( yyc, "[" );
                     hb_csEmitExpr( pItem, yyc, HB_FALSE );
                     fprintf( yyc, "] = " );
                  }
                  pItem = pItem->pNext;
                  hb_csExpectLiteral( pP ? pP->szType : NULL, pItem );
                  hb_csEmitExpr( pItem, yyc, HB_FALSE );
                  pItem = pItem->pNext;
                  fprintf( yyc, "%s\n", pItem ? "," : "" );
               }
               s_iExprIndent = iEntryInd;
               fprintf( yyc, "%*s}", iInd - 4, "" );
               break;
            }
            /* C# key type for this literal: its own literal keys win
               (any numeric key → long); an empty/unlabeled literal
               inherits s_szHashKeyCs, which decl-init emission points
               at the declared variable's key type so
               `LOCAL hById := { => }` matches its
               OrderedDictionary<long, dynamic> declaration. */
            const char * szKeyCs = s_szHashKeyCs;
            if( hb_astHashKeyKind( szExpect ) )
               szKeyCs = hb_csHashKeyCsFor( szExpect );   /* the declaration's */
            else
            {
               PHB_EXPR pKey = pExpr->value.asList.pExprList;
               while( pKey )
               {
                  if( pKey->ExprType == HB_ET_NUMERIC )
                     { szKeyCs = "long"; break; }
                  if( pKey->ExprType == HB_ET_STRING )
                     { szKeyCs = "string"; break; }
                  if( ! pKey->pNext )
                     break;
                  pKey = pKey->pNext->pNext;
               }
            }

            /* "Complex" = any value is itself a hash or array literal.
               A flag/config dict like Flags_shFlags has one nested
               meta-hash per key and reads as a 500KB single line in
               the historical layout. */
            for( pItem = pExpr->value.asList.pExprList; pItem; )
            {
               PHB_EXPR pVal = pItem->pNext;
               iPairs++;
               if( ! pVal )
                  break;
               if( pVal->ExprType == HB_ET_HASH ||
                   pVal->ExprType == HB_ET_ARRAY )
                  fComplex = HB_TRUE;
               pItem = pVal->pNext;
            }

            /* Break at the commas — one `{ key, value },` per line —
               for any nested initializer or more than one pair: a pair
               is an initializer itself, so a hash of two reads as a
               literal of literals, which an array of them is laid out
               as too (Alex, 2026-10-17; until then only a nested
               initializer or more than four pairs broke, and a
               jsonify-style payload dict in argument position was one
               multi-KB line). A hash of one pair, or none, stays
               inline. Where no declaration set a column (s_iExprIndent
               0: a statement, an argument) the braces stand at the level
               of the line the literal opens on and the pairs one deeper. */
            if( iInd <= 0 && ( fComplex || iPairs > 1 ) )
               iInd = hb_csLiteralColumn();

            if( fComplex || iPairs > 1 )
            {
               fprintf( yyc, "new OrderedDictionary<%s, %s>\n%*s{\n",
                        szKeyCs, szValCs, iInd - 4, "" );
               /* Bump indent so a nested complex hash/array (if we add
                  one to the heuristic later) lines its own children up
                  one level deeper. Restored on the way out. */
               s_iExprIndent = iInd + 4;
               for( pItem = pExpr->value.asList.pExprList; pItem; )
               {
                  fprintf( yyc, "%*s{ ", iInd, "" );
                  hb_csEmitExpr( pItem, yyc, HB_FALSE );
                  pItem = pItem->pNext;
                  if( pItem )
                  {
                     fprintf( yyc, ", " );
                     hb_csExpectLiteral( szValType, pItem );
                     hb_csEmitExpr( pItem, yyc, HB_FALSE );
                     pItem = pItem->pNext;
                  }
                  fprintf( yyc, " }%s\n", pItem ? "," : "" );
               }
               s_iExprIndent = iEntryInd;
               fprintf( yyc, "%*s}", iInd - 4, "" );
            }
            else if( iPairs == 0 )
               fprintf( yyc, "new OrderedDictionary<%s, %s>()", szKeyCs, szValCs );
            else
            {
               fprintf( yyc, "new OrderedDictionary<%s, %s> { ", szKeyCs, szValCs );
               pItem = pExpr->value.asList.pExprList;
               while( pItem )
               {
                  fprintf( yyc, "{ " );
                  hb_csEmitExpr( pItem, yyc, HB_FALSE );
                  pItem = pItem->pNext;
                  if( pItem )
                  {
                     fprintf( yyc, ", " );
                     hb_csExpectLiteral( szValType, pItem );
                     hb_csEmitExpr( pItem, yyc, HB_FALSE );
                     pItem = pItem->pNext;
                  }
                  fprintf( yyc, " }" );
                  if( pItem )
                     fprintf( yyc, ", " );
               }
               fprintf( yyc, " }" );
            }
         }
         break;

      case HB_ET_IIF:
         /* IIF(cond, true, false) → (cond ? true : false) */
         if( pExpr->value.asList.pExprList )
         {
            PHB_EXPR pCond = pExpr->value.asList.pExprList;
            HB_BOOL fWrap = hb_csConditionNeedsBoolUnwrap( pCond );
            /* what the iif() goes into is what a literal in either value
               must be: `::anX := iif( a == NIL, {}, AClone( a ) )` */
            const char * szExpect = s_szIifHbType;
            s_szIifHbType = NULL;
            fprintf( yyc, "(" );
            hb_csEmitExpr( pCond, yyc, HB_FALSE );
            if( fWrap )
               fprintf( yyc, " == true" );
            if( pCond->pNext )
            {
               PHB_EXPR pTrue = pCond->pNext;
               PHB_EXPR pFalse = pTrue->pNext;
               fprintf( yyc, " ? " );
               if( pTrue->ExprType == HB_ET_NONE )
                  fprintf( yyc, "default" );
               else
               {
                  hb_csExpectLiteral( szExpect, pTrue );
                  hb_csEmitExpr( pTrue, yyc, HB_FALSE );
               }
               fprintf( yyc, " : " );
               if( pFalse && pFalse->ExprType != HB_ET_NONE )
               {
                  hb_csExpectLiteral( szExpect, pFalse );
                  hb_csEmitExpr( pFalse, yyc, HB_FALSE );
               }
               else
                  fprintf( yyc, "default" );
            }
            fprintf( yyc, ")" );
         }
         break;

      case HB_ET_LIST:
      case HB_ET_ARGLIST:
      case HB_ET_MACROARGLIST:
         {
            PHB_EXPR pItem = pExpr->value.asList.pExprList;
            /* `...` call argument and `{ ... }` array-spread literal
               both arrive as an HB_ET_ARGLIST with `reference=TRUE`
               and an empty child list (see hb_compExprNewArgRef).
               Emit `hbva` — the lambda's vararg array — which lines
               up with the name used by the HB_ET_CODEBLOCK VPARAMS
               emission above and by the vararg preamble in
               hb_csEmitFunc. Callee must accept `params dynamic[]`;
               the scanner flags the callee (fCalledVarargs) so its
               signature widens to match. */
            if( pExpr->ExprType == HB_ET_ARGLIST &&
                pExpr->value.asList.reference && ! pItem )
            {
               fprintf( yyc, "hbva" );
               break;
            }
            /* Multi-element HB_ET_LIST is Harbour's comma-operator —
               `(a, b)` evaluates both and returns the last value. C#
               has no equivalent in expression position. Emit a
               `default` placeholder and a warning so the rest of the
               file still compiles and downstream callers of any
               FUNCTIONs/PROCs defined here still resolve. The one
               broken expression will fail at runtime if it executes,
               but the source rarely hits these paths. HB_ET_ARGLIST
               and _MACROARGLIST are real argument lists and keep the
               comma-separated emit. */
            if( pExpr->ExprType == HB_ET_LIST && pItem && pItem->pNext )
            {
               /* Name the leading sub-expressions so the construct is
                  findable — the line number alone has proven too
                  coarse for a 2000-line file. */
               char szDesc[ 160 ];
               char szParts[ 96 ] = "";
               PHB_EXPR pI = pItem;
               int n;
               for( n = 0; pI && n < 3; pI = pI->pNext, n++ )
               {
                  const char * szN = "<expr>";
                  if( pI->ExprType == HB_ET_VARIABLE )
                     szN = pI->value.asSymbol.name;
                  else if( pI->ExprType == HB_ET_FUNCALL &&
                           pI->value.asFunCall.pFunName &&
                           pI->value.asFunCall.pFunName->ExprType ==
                              HB_ET_FUNNAME )
                     szN = pI->value.asFunCall.pFunName->value.asSymbol.name;
                  else if( pI->ExprType == HB_ET_STRING )
                     szN = "<string>";
                  else if( pI->ExprType == HB_ET_NUMERIC )
                     szN = "<num>";
                  if( n )
                     hb_strncat( szParts, ", ", sizeof( szParts ) - 1 );
                  hb_strncat( szParts, szN, sizeof( szParts ) - 1 );
               }
               hb_snprintf( szDesc, sizeof( szDesc ),
                            "comma-operator (%s%s)", szParts,
                            pI ? ", ..." : "" );
               hb_csWarnUnsupported( szDesc );
               fprintf( yyc, "%s", hb_csRuntime( "MacroStub" ) );
               break;
            }
            {
               /* A single-element LIST is either:
                    (a) a source-level `(expr)` parenthesization, OR
                    (b) the parser's auto-wrap around IF/WHILE/RETURN
                        conditions, assignment RHS, etc.
                  We can't tell them apart structurally, but context
                  resolves it: when fParen=true (we're nested inside
                  another op), the parens matter — preserve them.
                  Without preservation, `IF !(a + b == c)` would emit
                  as `!a + b == c` and the unary `!` would bind only
                  to `a` (Harbour's .NOT. has low precedence; C#'s !
                  has highest).
                  When fParen=false (top level — IF condition, RHS,
                  arg slot), the wrap is parser bookkeeping; peel it
                  so we don't emit `if ((cond))`. */
               HB_BOOL fSingle = pItem && ! pItem->pNext;
               HB_BOOL fEmitParen = fSingle && fParen;
               if( fEmitParen )
                  fprintf( yyc, "(" );
               while( pItem )
               {
                  hb_csEmitExpr( pItem, yyc, HB_FALSE );
                  pItem = pItem->pNext;
                  if( pItem )
                     fprintf( yyc, ", " );
               }
               if( fEmitParen )
                  fprintf( yyc, ")" );
            }
         }
         break;

      case HB_ET_MACRO:
      {
         /* Macros (`&name`) can't be transpiled. Surface a W0016
            warning and emit an `HbRuntime.MacroStub` placeholder — a
            bare `default` won't do where an identifier is required
            (e.g. member access `oObj.&name` would leave nothing after
            the dot). The rest of the .cs still emits so downstream
            callers keep compiling. */
         const char * szMacro = pExpr->value.asMacro.szMacro;
         char szDesc[ 128 ];
         hb_snprintf( szDesc, sizeof( szDesc ), "macro &%s",
                      szMacro ? szMacro : "?" );
         hb_csWarnUnsupported( szDesc );
         fprintf( yyc, "%s", hb_csRuntime( "MacroStub" ) );
         break;
      }

      case HB_ET_ALIASVAR:
         /* Harbour's parser auto-wraps identifiers it can't resolve
            against the current scope as implicit memvar aliases —
            producing HB_ET_ALIASVAR with a bare HB_ET_ALIAS keyword
            on the alias side. This happens in two situations real
            codebases hit all the time:

              1) Case-typo'd locals. Harbour is case-insensitive but
                 the parser stores the first-seen casing as the local's
                 canonical name, so a later reference with different
                 case (`aRetval` vs `aRetVal`) fails to resolve and gets
                 wrapped. We catch these by doing a case-insensitive
                 lookup against the current function's locals list and
                 emitting the canonical name unwrapped.

              2) Real unqualified memvars (PRIVATE/PUBLIC). These can't
                 be resolved at emit time and get emitted as bare
                 identifiers — C# will complain, but with a clean
                 "undefined identifier" rather than malformed syntax.

            Named-alias references (`WORKAREA->field`) keep the comment
            fallback, which stays syntactically broken but is at least
            recognizable for triage. */
         if( pExpr->value.asAlias.pAlias &&
             pExpr->value.asAlias.pAlias->ExprType == HB_ET_ALIAS &&
             pExpr->value.asAlias.pVar &&
             pExpr->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
         {
            const char * szVarName = pExpr->value.asAlias.pVar->value.asSymbol.name;
            const char * szLocal = hb_csResolveLocal( szVarName );
            if( szLocal )
            {
               /* Known case-typo'd local — emit canonical form. */
               fprintf( yyc, "%s", szLocal );
            }
            else if( s_pRefTab && hb_refTabIsPublic( s_pRefTab, szVarName ) )
            {
               /* PUBLIC variable that the parser auto-wrapped as a
                  `MEMVAR->aName` alias because hb_compVariableFind
                  doesn't resolve PUBLICs at parse time. The PUBLIC
                  owner emits a bare `public static dynamic <name>;`
                  field, so references — including this alias-wrapped
                  one — must bind bare. Prioritised over the
                  IsFileMemvar branch because that registry
                  double-duties as a PUBLIC-owner dedup set (see the
                  HB_AST_PUBLIC walker below), which would otherwise
                  steer PUBLIC refs into the file-mangled path and
                  CS0103 (`hwfinit_aHWFlag` when the field is plain
                  `aHWFlag`). */
               fprintf( yyc, "%s", szVarName );
            }
            else if( hb_csIsFileStatic( szVarName ) )
            {
               /* File-scope STATIC the parser auto-wrapped as an
                  implicit alias (happens for indexed references
                  like `saPOSList[i]` — parser doesn't consult the
                  file-static registry). Same recovery as the case-
                  typo'd local above; emit the mangled field name
                  instead of the @-prefix syntactic-survival branch. */
               char szFld[ 256 ];
               fprintf( yyc, "%s",
                        hb_csStaticFieldName(
                           hb_csFileStaticIdx( szVarName ),
                           szFld, sizeof( szFld ) ) );
            }
            else if( hb_csIsFileMemvar( szVarName ) )
            {
               fprintf( yyc, "%s_%s", s_szFileBase,
                        hb_csFileMemvarCanon( szVarName ) );
            }
            else
            {
               /* Unknown identifier wrapped as implicit alias. Could
                  be a workarea field (`Flags->string`), an undeclared
                  memvar, or a name-collision with a C# keyword
                  (`string`, `int`, `float`, `true`, etc.). Emit a
                  verbatim identifier via `@`-prefix so C# keywords
                  don't turn into syntax errors — unresolved refs
                  still fall through to the runtime's memvar lookup
                  and surface cleanly there rather than breaking the
                  entire file's syntax. */
               fprintf( yyc, "@%s", szVarName ? szVarName : "" );
            }
         }
         else
         {
            /* Named-alias reference (WORKAREA->field). Unsupported in C#
               output — surface a W0016 warning and emit a placeholder so
               the rest of the .cs stays syntactically valid and
               downstream callers keep compiling. */
            const char * szAlias = ( pExpr->value.asAlias.pAlias &&
                                     pExpr->value.asAlias.pAlias->ExprType == HB_ET_ALIAS )
                                   ? pExpr->value.asAlias.pAlias->value.asSymbol.name : NULL;
            const char * szVar = ( pExpr->value.asAlias.pVar &&
                                   pExpr->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
                                 ? pExpr->value.asAlias.pVar->value.asSymbol.name : NULL;
            char szDesc[ 128 ];
            hb_snprintf( szDesc, sizeof( szDesc ), "ALIAS reference %s->%s",
                         szAlias ? szAlias : "?", szVar ? szVar : "?" );
            hb_csWarnUnsupported( szDesc );
            fprintf( yyc, "%s", hb_csRuntime( "MacroStub" ) );
         }
         break;

      case HB_ET_ALIASEXPR:
      {
         const char * szAlias = ( pExpr->value.asAlias.pAlias &&
                                  pExpr->value.asAlias.pAlias->ExprType == HB_ET_ALIAS )
                                ? pExpr->value.asAlias.pAlias->value.asSymbol.name : NULL;
         char szDesc[ 128 ];
         hb_snprintf( szDesc, sizeof( szDesc ), "ALIAS expression %s->(...)",
                      szAlias ? szAlias : "?" );
         hb_csWarnUnsupported( szDesc );
         fprintf( yyc, "%s", hb_csRuntime( "MacroStub" ) );
         break;
      }

      case HB_ET_ALIAS:
         /* Bare alias keyword (FIELD, MEMVAR, or the implicit wrapper
            the parser inserts for unresolved identifiers). When it
            appears outside an ALIASVAR wrapper — which shouldn't happen
            in well-formed code but occasionally does in the tail of an
            ALIASVAR's alias side that escaped the HB_ET_ALIASVAR handler
            above — emit the keyword name as a comment so downstream
            context is preserved instead of producing `unknown expr type 26`. */
         fprintf( yyc, "/* %s */",
                  pExpr->value.asSymbol.name ? pExpr->value.asSymbol.name : "ALIAS" );
         break;

      case HB_ET_CODEBLOCK:
         {
            PHB_CBVAR pVar = pExpr->value.asCodeblock.pLocals;
            HB_BOOL fVParams =
               ( pExpr->value.asCodeblock.flags & HB_BLOCK_VPARAMS ) != 0;
            const char * aszHb[ HB_CS_MAXCBPARAMS ];
            char szFunc[ 512 ];
            int j;
            /* the element type the call around it gave, for this block only */
            const char * szElem = s_szCbElemType;
            int nElem = s_nCbElemParams;
            s_szCbElemType = NULL;
            s_nCbElemParams = 0;
            if( fVParams )
               for( j = 0; j < HB_CS_MAXCBPARAMS; j++ )
                  aszHb[ j ] = NULL;
            else
               hb_csBlockSig( pExpr, szElem, nElem, aszHb, szFunc, sizeof( szFunc ) );
            if( s_iCbScope < HB_CS_MAXCBSCOPE )
            {
               s_apCbScope[ s_iCbScope ] = pVar;
               for( j = 0; j < HB_CS_MAXCBPARAMS; j++ )
                  s_aszCbType[ s_iCbScope ][ j ] = aszHb[ j ];
            }
            s_iCbScope++;
            if( fVParams )
            {
               /* `{|...| body}` — emit as a Func<dynamic[], dynamic>
                  so the lambda has a uniform shape that HbRuntime.EVAL
                  (and downstream callers that treat the block as
                  dynamic) can invoke by packing args into an array.
                  Named params listed before `...` bind to the leading
                  slots of `hbva`.

                  The body is emitted as a statement (expression + ';')
                  followed by `return null` rather than `return expr`,
                  because `...` codeblocks overwhelmingly forward to a
                  procedure (`Echo(...)`) whose call can't legally sit
                  on the right of `return` in C# (void has no value).
                  Harbour blocks then naturally evaluate to NIL, which
                  matches `return null`. */
               fprintf( yyc, "((Func<dynamic[], dynamic>)((dynamic[] hbva) => { " );
               {
                  int iLocal = 0;
                  while( pVar )
                  {
                     fprintf( yyc, "dynamic %s = hbva.Length > %d ? hbva[%d] : null; ",
                              pVar->szName, iLocal, iLocal );
                     pVar = pVar->pNext;
                     iLocal++;
                  }
               }
               {
                  /* every expression of `{|...| a, b }` in order; the
                     last one keeps the single-expression form */
                  PHB_EXPR pBody = pExpr->value.asCodeblock.pExprList;
                  for( ; pBody && pBody->pNext; pBody = pBody->pNext )
                     hb_csEmitBlockStmt( pBody, yyc );
                  if( pBody )
                  {
                     hb_csEmitExpr( pBody, yyc, HB_FALSE );
                     fprintf( yyc, "; " );
                  }
               }
               fprintf( yyc, "return null; }))" );
            }
            else
            {
               /* Wrap the lambda in an explicit `(Func<...>)` cast. C#
                  can't infer a delegate type when the lambda is passed to
                  a `dynamic`-typed parameter (CS1660), which is the common
                  case for HbRuntime helpers like AScan / AEval that take
                  an arbitrary code block. The signature is hb_csBlockSig's:
                  a parameter typed by its name or the array it scans, the
                  result by the body. */
               fprintf( yyc, "((%s)(", szFunc );
               if( pVar )
               {
                  fprintf( yyc, "(" );
                  while( pVar )
                  {
                     fprintf( yyc, "%s", pVar->szName );
                     pVar = pVar->pNext;
                     if( pVar )
                        fprintf( yyc, ", " );
                  }
                  fprintf( yyc, ")" );
               }
               else
                  fprintf( yyc, "()" );
               fprintf( yyc, " => " );
               if( pExpr->value.asCodeblock.pExprList &&
                   pExpr->value.asCodeblock.pExprList->pNext )
               {
                  /* `{|| a, b, c }` evaluates a, b and c in order and
                     yields c: a statement lambda, every expression but
                     the last a statement (hb_csEmitBlockStmt), the last
                     returned. The body is a chain on pNext, and emitting
                     only its head once dropped everything after the
                     first expression without a word. */
                  PHB_EXPR pBody = pExpr->value.asCodeblock.pExprList;
                  fprintf( yyc, "{ " );
                  for( ; pBody->pNext; pBody = pBody->pNext )
                     hb_csEmitBlockStmt( pBody, yyc );
                  if( hb_csIsProcedureCall( pBody ) )
                  {
                     /* the last a PROCEDURE: the block's value is NIL */
                     hb_csEmitBlockStmt( pBody, yyc );
                     fprintf( yyc, "return null; }" );
                  }
                  else
                  {
                     fprintf( yyc, "return " );
                     hb_csEmitExpr( pBody, yyc, HB_FALSE );
                     fprintf( yyc, "; }" );
                  }
               }
               else if( pExpr->value.asCodeblock.pExprList &&
                        hb_csIsProcedureCall( pExpr->value.asCodeblock.pExprList ) )
               {
                  /* `{|x| Proc( x )}`: a PROCEDURE has no value, so the
                     block calls it and yields NIL */
                  fprintf( yyc, "{ " );
                  hb_csEmitBlockStmt( pExpr->value.asCodeblock.pExprList, yyc );
                  fprintf( yyc, "return null; }" );
               }
               else if( pExpr->value.asCodeblock.pExprList )
                  hb_csEmitExpr( pExpr->value.asCodeblock.pExprList, yyc, HB_FALSE );
               fprintf( yyc, "))" );
            }
            s_iCbScope--;
         }
         break;

      case HB_ET_DATE:
      {
         int iYear, iMonth, iDay;
         hb_dateDecode( pExpr->value.asDate.lDate, &iYear, &iMonth, &iDay );
         if( iYear == 0 && iMonth == 0 && iDay == 0 )
            fprintf( yyc, "default(DateOnly)" );
         else
            fprintf( yyc, "new DateOnly(%d, %d, %d)", iYear, iMonth, iDay );
         break;
      }

      case HB_ET_TIMESTAMP:
      {
         int iYear, iMonth, iDay, iHour, iMin, iSec, iMSec;
         hb_dateDecode( pExpr->value.asDate.lDate, &iYear, &iMonth, &iDay );
         hb_timeDecode( pExpr->value.asDate.lTime, &iHour, &iMin, &iSec, &iMSec );
         if( iYear == 0 && iMonth == 0 && iDay == 0 &&
             iHour == 0 && iMin == 0 && iSec == 0 && iMSec == 0 )
            fprintf( yyc, "default(DateTime)" );
         else
            fprintf( yyc, "new DateTime(%d, %d, %d, %d, %d, %d, %d)",
                     iYear, iMonth, iDay, iHour, iMin, iSec, iMSec );
         break;
      }

      case HB_ET_RTVAR:
         if( pExpr->value.asRTVar.szName )
            fprintf( yyc, "%s", pExpr->value.asRTVar.szName );
         else if( pExpr->value.asRTVar.pMacro )
            hb_csEmitExpr( pExpr->value.asRTVar.pMacro, yyc, HB_FALSE );
         break;

      case HB_ET_SETGET:
         /* Propagate fParen so wrapped ASSIGN can self-parenthesize
            when in a disambiguation context. */
         hb_csEmitExpr( pExpr->value.asSetGet.pVar, yyc, fParen );
         break;

      case HB_EO_NEGATE:
         fprintf( yyc, "-" );
         hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_TRUE );
         break;

      case HB_EO_NOT:
      {
         /* Harbour's `!` binds looser than every relational and
            arithmetic operator, so `!Left( c, 3 ) == "TH-"` is
            `!( Left( c, 3 ) == "TH-" )`; C#'s binds tighter than all of
            them, and the AST keeps only the parentheses the source
            wrote. A binary operand is wrapped; `$` and `^` emit as calls
            and need nothing. */
         PHB_EXPR pOperand = pExpr->value.asOperator.pLeft;
         HB_BOOL fWrap = pOperand &&
                         pOperand->ExprType >= HB_EO_EQUAL &&
                         pOperand->ExprType <= HB_EO_MOD &&
                         pOperand->ExprType != HB_EO_IN;
         fprintf( yyc, fWrap ? "!(" : "!" );
         hb_csEmitExpr( pOperand, yyc, ! fWrap );
         if( fWrap )
            fprintf( yyc, ")" );
         break;
      }

      case HB_EO_PREINC:
         if( hb_csEmitDateStep( pExpr->value.asOperator.pLeft, 1, yyc ) )
            break;
         fprintf( yyc, "++" );
         hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_TRUE );
         break;

      case HB_EO_PREDEC:
         if( hb_csEmitDateStep( pExpr->value.asOperator.pLeft, -1, yyc ) )
            break;
         fprintf( yyc, "--" );
         hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_TRUE );
         break;

      case HB_EO_POSTINC:
         if( hb_csEmitDateStep( pExpr->value.asOperator.pLeft, 1, yyc ) )
            break;
         hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_TRUE );
         fprintf( yyc, "++" );
         break;

      case HB_EO_POSTDEC:
         if( hb_csEmitDateStep( pExpr->value.asOperator.pLeft, -1, yyc ) )
            break;
         hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_TRUE );
         fprintf( yyc, "--" );
         break;

      default:
         /* Binary operators */
         if( pExpr->ExprType >= HB_EO_ASSIGN && pExpr->ExprType <= HB_EO_PREDEC )
         {
            /* A hash literal assigned to a variable takes that variable's
               key type, as a declaration's initializer does (HB_ET_HASH
               reads s_szHashKeyCs): `hById := { => }` on an integer-keyed
               hash is an OrderedDictionary<long, dynamic>, not the string-
               keyed default that C# cannot assign to it. */
            const char * szSavedKey = s_szHashKeyCs;
            if( pExpr->ExprType == HB_EO_ASSIGN &&
                pExpr->value.asOperator.pLeft &&
                pExpr->value.asOperator.pRight &&
                pExpr->value.asOperator.pRight->ExprType == HB_ET_HASH )
            {
               /* a variable by its type; a member (`::hnRows := { => }`)
                  or a file static parsed as MEMVAR->name by its name */
               PHB_EXPR pLeft = pExpr->value.asOperator.pLeft;
               if( pLeft->ExprType == HB_ET_VARIABLE )
                  s_szHashKeyCs = hb_csHashKeyCsFor(
                     hb_csArgVarType( pLeft->value.asSymbol.name ) );
               else if( pLeft->ExprType == HB_ET_SEND &&
                        pLeft->value.asMessage.szMessage )
                  s_szHashKeyCs = hb_csHashKeyCsFor( hb_astInferType(
                     pLeft->value.asMessage.szMessage, NULL ) );
               else if( pLeft->ExprType == HB_ET_ALIASVAR &&
                        pLeft->value.asAlias.pVar &&
                        pLeft->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
                  s_szHashKeyCs = hb_csHashKeyCsFor( hb_csArgVarType(
                     pLeft->value.asAlias.pVar->value.asSymbol.name ) );
            }

            /* Handle special operators */
            if( pExpr->ExprType == HB_EO_POWER )
            {
               /* a ^ b → HbRuntime.Pow(a, b). Not Math.Pow: that
                  returns double, which then poisons surrounding
                  decimal arithmetic (e.g. `x % (2 ^ 31)` → CS0019
                  decimal-vs-double). hbtypes.c infers ^ as NUMERIC
                  (decimal), so the emitted call must return decimal
                  too. */
               fprintf( yyc, "%s(", hb_csRuntime( "Pow" ) );
               hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_FALSE );
               fprintf( yyc, ", " );
               hb_csEmitExpr( pExpr->value.asOperator.pRight, yyc, HB_FALSE );
               fprintf( yyc, ")" );
            }
            else if( pExpr->ExprType == HB_EO_IN )
            {
               /* a $ b → HbRuntime.HbIn(a, b). Dispatches at runtime:
                  string b → substring, hash b → key containment.
                  b.Contains(a) only works for strings — a Dictionary
                  has ContainsKey, not Contains. */
               fprintf( yyc, "%s(", hb_csRuntime( "HbIn" ) );
               hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_FALSE );
               fprintf( yyc, ", " );
               hb_csEmitExpr( pExpr->value.asOperator.pRight, yyc, HB_FALSE );
               fprintf( yyc, ")" );
            }
            else if( hb_csIsIntWriteOp( pExpr->ExprType ) &&
                     pExpr->value.asOperator.pLeft &&
                     ( ( pExpr->value.asOperator.pLeft->ExprType ==
                            HB_ET_VARIABLE &&
                         hb_csVarIsInteger(
                            pExpr->value.asOperator.pLeft->value.asSymbol.name ) ) ||
                       hb_csSendMemberIsInteger(
                          pExpr->value.asOperator.pLeft ) ) &&
                     hb_csNeedsIntCast( pExpr->value.asOperator.pRight ) )
            {
               /* Write into an int-typed variable (a Pass 2.5 local, a
                  file STATIC seeded from a define) or a class member
                  declared integral (Self `as int`, or any class-typed
                  receiver's AS INTEGER member via the scan-registered
                  Class::member reftab rows) — coerce the RHS, for `:=`
                  and the compound `+=` family alike. */
               hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_FALSE );
               fprintf( yyc, "%s(long)(", hb_csOperatorStr( pExpr->ExprType ) );
               hb_csEmitExpr( pExpr->value.asOperator.pRight, yyc, HB_FALSE );
               fprintf( yyc, ")" );
            }
            else if( pExpr->ExprType == HB_EO_DIV &&
                     hb_csExprIsCsIntegral( pExpr->value.asOperator.pLeft ) &&
                     hb_csExprIsCsIntegral( pExpr->value.asOperator.pRight ) )
            {
               /* Harbour `/` is ALWAYS float (7/2 == 3.5); C# int/int
                  truncates. Both operands are statically C#-integral
                  here, so force decimal division by casting the left
                  operand. A decimal on either side already gives
                  decimal division — this fires only when both sides
                  are int-shaped, so ordinary decimal divisions stay
                  cast-free. This is what lets int/long typing (Pass
                  2.5 locals, int defines, ORM fields, AS INTEGER/AS
                  LONG members) spread without division semantics
                  pushing everything back to decimal. */
               if( fParen )
                  fprintf( yyc, "(" );
               fprintf( yyc, "(decimal)(" );
               hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_FALSE );
               fprintf( yyc, ") / " );
               hb_csEmitExpr( pExpr->value.asOperator.pRight, yyc, HB_TRUE );
               if( fParen )
                  fprintf( yyc, ")" );
            }
            else if( pExpr->ExprType == HB_EO_ASSIGN &&
                     pExpr->value.asOperator.pLeft &&
                     pExpr->value.asOperator.pLeft->ExprType == HB_ET_SEND &&
                     pExpr->value.asOperator.pLeft->value.asMessage.pMessage &&
                     pExpr->value.asOperator.pLeft->value.asMessage.pMessage->ExprType == HB_ET_MACRO )
            {
               /* obj:&(name) := value → HbRuntime.SETMEMBER(obj, name, value) */
               PHB_EXPR pSend  = pExpr->value.asOperator.pLeft;
               PHB_EXPR pMacro = pSend->value.asMessage.pMessage;
               PHB_EXPR pObj   = pSend->value.asMessage.pObject;

               fprintf( yyc, "%s(", hb_csRuntime( "SETMEMBER" ) );
               if( pObj )
               {
                  if( pObj->ExprType == HB_ET_VARIABLE &&
                      hb_stricmp( pObj->value.asSymbol.name, "Self" ) == 0 )
                     fprintf( yyc, "this" );
                  else
                     hb_csEmitExpr( pObj, yyc, HB_FALSE );
               }
               else if( s_pWithObject )
                  hb_csEmitExpr( s_pWithObject, yyc, HB_FALSE );
               fprintf( yyc, ", " );
               if( pMacro->value.asMacro.pExprList )
                  hb_csEmitExpr( pMacro->value.asMacro.pExprList, yyc, HB_FALSE );
               else if( pMacro->value.asMacro.szMacro )
               {
                  const char * szResolved =
                     hb_csResolveLocal( pMacro->value.asMacro.szMacro );
                  fprintf( yyc, "%s",
                           szResolved ? szResolved : pMacro->value.asMacro.szMacro );
               }
               fprintf( yyc, ", " );
               hb_csEmitExpr( pExpr->value.asOperator.pRight, yyc, HB_FALSE );
               fprintf( yyc, ")" );
            }
            else if( ( pExpr->ExprType == HB_EO_PLUS ||
                       pExpr->ExprType == HB_EO_MINUS ||
                       pExpr->ExprType == HB_EO_PLUSEQ ||
                       pExpr->ExprType == HB_EO_MINUSEQ ) &&
                     hb_csEmitDateArith( pExpr, yyc, fParen ) )
            {
               /* emitted: a day count or DateOnly.AddDays */
            }
            else if( ( pExpr->ExprType == HB_EO_LT ||
                       pExpr->ExprType == HB_EO_LE ||
                       pExpr->ExprType == HB_EO_GT ||
                       pExpr->ExprType == HB_EO_GE ) &&
                     hb_csEmitStrOrder( pExpr, yyc ) )
            {
               /* emitted: HbRuntime.StrCmp( a, b ) <op> 0 */
            }
            else
            {
               HB_BOOL fNeedParen = HB_FALSE;
               if( fParen )
               {
                  PHB_EXPR pLeft = pExpr->value.asOperator.pLeft;
                  PHB_EXPR pRight = pExpr->value.asOperator.pRight;
                  /* Assignment has Harbour-expression semantics (`:=`
                     returns the assigned value) and is commonly used
                     inside comparisons — `(h := FCreate(...)) < 0`.
                     In Harbour the parens are required to bind `<` to
                     the result. When this expression is itself a
                     child of another binop (fParen set by the parent),
                     emit parens ourselves if we're the ASSIGN — C#
                     `=` has lower precedence than `<`, so without
                     them the parent would parse as `h = (call < 0)`,
                     a bool→decimal assignment and a wrong result. */
                  if( pExpr->ExprType == HB_EO_ASSIGN ||
                      pExpr->ExprType == HB_EO_PLUSEQ ||
                      pExpr->ExprType == HB_EO_MINUSEQ ||
                      pExpr->ExprType == HB_EO_MULTEQ ||
                      pExpr->ExprType == HB_EO_DIVEQ ||
                      pExpr->ExprType == HB_EO_MODEQ ||
                      pExpr->ExprType == HB_EO_EXPEQ )
                     fNeedParen = HB_TRUE;
                  else if( ( pLeft && pLeft->ExprType >= HB_EO_ASSIGN &&
                             pLeft->ExprType < pExpr->ExprType ) ||
                           ( pRight && pRight->ExprType >= HB_EO_ASSIGN &&
                             pRight->ExprType < pExpr->ExprType ) )
                     fNeedParen = HB_TRUE;
               }
               if( fNeedParen )
                  fprintf( yyc, "(" );
               hb_csEmitExpr( pExpr->value.asOperator.pLeft, yyc, HB_TRUE );
               fprintf( yyc, "%s", hb_csOperatorStr( pExpr->ExprType ) );
               if( pExpr->ExprType == HB_EO_ASSIGN )
               {
                  /* a subclass's name or declaration given its parent */
                  const char * szDown = hb_csAssignDowncast(
                     pExpr->value.asOperator.pLeft, pExpr->value.asOperator.pRight );
                  if( szDown )
                     fprintf( yyc, "(%s)", szDown );
                  hb_csExpectLiteral( hb_csAssignTargetHbType( pExpr->value.asOperator.pLeft ),
                                      pExpr->value.asOperator.pRight );
               }
               hb_csEmitExpr( pExpr->value.asOperator.pRight, yyc, HB_TRUE );
               if( fNeedParen )
                  fprintf( yyc, ")" );
            }
            s_szHashKeyCs = szSavedKey;
         }
         else
         {
            fprintf( yyc, "/* unknown expr type %d */", pExpr->ExprType );
         }
         break;
   }
}

/* ---- Reachability ----

   Harbour requires a FUNCTION to end with RETURN — a level-1 warning
   otherwise, and the corpus builds with -w3 -es2 — so a function whose
   last real statement never completes (IF/ELSE with every arm
   returning, DO CASE with OTHERWISE all returning, DO WHILE .T. with no
   EXIT) still carries a final RETURN that no path reaches, and C# flags
   it (CS0162). The emitter skips exactly that statement. The same
   predicate decides whether a SWITCH case needs its trailing `break;`,
   and it looks past comment nodes: a comment preserved after `exit` /
   `return` used to hide the jump and earn the case a second `break;`. */

static PHB_AST_NODE s_pDroppedReturn = NULL;  /* set while emitting a body */

static PHB_AST_NODE hb_csBlockFirstStmt( PHB_AST_NODE pBlock )
{
   if( ! pBlock )
      return NULL;
   return pBlock->type == HB_AST_BLOCK ? pBlock->value.asBlock.pFirst : pBlock;
}

/* Last statement of a block, ignoring trailing comment nodes. */
static PHB_AST_NODE hb_csBlockLastStmt( PHB_AST_NODE pBlock )
{
   PHB_AST_NODE p, pLast = NULL;
   for( p = hb_csBlockFirstStmt( pBlock ); p; p = p->pNext )
      if( p->type != HB_AST_COMMENT )
         pLast = p;
   return pLast;
}

/* True when the loop body holds an EXIT that leaves THIS loop. Nested
   loops and SWITCHes own their EXITs, so they are not entered. */
static HB_BOOL hb_csLoopBodyHasExit( PHB_AST_NODE pBlock )
{
   PHB_AST_NODE p;
   for( p = hb_csBlockFirstStmt( pBlock ); p; p = p->pNext )
   {
      switch( p->type )
      {
         case HB_AST_EXIT:
            return HB_TRUE;
         case HB_AST_IF:
         {
            PHB_AST_NODE pElseIf;
            if( hb_csLoopBodyHasExit( p->value.asIf.pThen ) ||
                hb_csLoopBodyHasExit( p->value.asIf.pElse ) )
               return HB_TRUE;
            for( pElseIf = p->value.asIf.pElseIfs; pElseIf; pElseIf = pElseIf->pNext )
               if( hb_csLoopBodyHasExit( pElseIf->value.asElseIf.pBody ) )
                  return HB_TRUE;
            break;
         }
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE pCase;
            for( pCase = p->value.asDoCase.pCases; pCase; pCase = pCase->pNext )
               if( hb_csLoopBodyHasExit( pCase->value.asCase.pBody ) )
                  return HB_TRUE;
            if( hb_csLoopBodyHasExit( p->value.asDoCase.pOtherwise ) )
               return HB_TRUE;
            break;
         }
         case HB_AST_BEGINSEQ:
            if( hb_csLoopBodyHasExit( p->value.asSeq.pBody ) ||
                hb_csLoopBodyHasExit( p->value.asSeq.pRecover ) ||
                hb_csLoopBodyHasExit( p->value.asSeq.pAlways ) )
               return HB_TRUE;
            break;
         case HB_AST_WITHOBJECT:
            if( hb_csLoopBodyHasExit( p->value.asWithObj.pBody ) )
               return HB_TRUE;
            break;
         case HB_AST_BLOCK:
            if( hb_csLoopBodyHasExit( p ) )
               return HB_TRUE;
            break;
         default:
            break;
      }
   }
   return HB_FALSE;
}

static HB_BOOL hb_csBlockNeverFallsThrough( PHB_AST_NODE pBlock, HB_BOOL fExitEnds );

/* True when control never continues from pStmt to the next statement
   of the same block. fExitEnds says what EXIT means at this point:
   inside a SWITCH case body it ends the case (C# `break;`), so it
   counts; asked about the statement AFTER a SWITCH, an EXIT in a case
   is how control gets there, so it does not. */
/* Does a statement-level #pragma BEGINCSHARP block end in `return …;` or
   `throw …;`? Its last statement is the text after the previous `;`,
   `{` or `}` before the final `;` — enough for the blocks this is for:
   a guarded Harbour stretch replaced by C# that returns or throws, with
   Harbour's RETURN left outside the guard (CS0162 on that RETURN). */
static HB_BOOL hb_csCSharpEndsWithJump( const char * szText )
{
   const char * pEnd;
   const char * p;

   if( ! szText )
      return HB_FALSE;
   pEnd = szText + strlen( szText );
   while( pEnd > szText && ( pEnd[ -1 ] == ' ' || pEnd[ -1 ] == '\t' ||
                             pEnd[ -1 ] == '\r' || pEnd[ -1 ] == '\n' ) )
      pEnd--;
   if( pEnd == szText || pEnd[ -1 ] != ';' )
      return HB_FALSE;
   p = pEnd - 1;
   while( p > szText && p[ -1 ] != ';' && p[ -1 ] != '{' && p[ -1 ] != '}' )
      p--;
   for( ;; )
   {
      while( p < pEnd && ( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ) )
         p++;
      if( p + 1 < pEnd && p[ 0 ] == '/' && p[ 1 ] == '/' )
      {
         while( p < pEnd && *p != '\n' )
            p++;
         continue;
      }
      break;
   }
   if( strncmp( p, "return", 6 ) == 0 && ( p[ 6 ] == ' ' || p[ 6 ] == ';' ||
                                            p[ 6 ] == '(' || p[ 6 ] == '\t' ) )
      return HB_TRUE;
   if( strncmp( p, "throw", 5 ) == 0 && ( p[ 5 ] == ' ' || p[ 5 ] == ';' ||
                                          p[ 5 ] == '\t' ) )
      return HB_TRUE;
   return HB_FALSE;
}

static HB_BOOL hb_csStmtNeverFallsThrough( PHB_AST_NODE pStmt, HB_BOOL fExitEnds )
{
   switch( pStmt->type )
   {
      case HB_AST_RETURN:
      case HB_AST_BREAK:
      case HB_AST_LOOP:
         return HB_TRUE;
      case HB_AST_CSHARP:
         return pStmt->value.asCSharp.fStatement &&
                hb_csCSharpEndsWithJump( pStmt->value.asCSharp.szText );
      case HB_AST_EXIT:
         return fExitEnds;
      case HB_AST_IF:
      {
         PHB_AST_NODE pElseIf;
         if( ! pStmt->value.asIf.pElse ||
             ! hb_csBlockNeverFallsThrough( pStmt->value.asIf.pThen, fExitEnds ) )
            return HB_FALSE;
         for( pElseIf = pStmt->value.asIf.pElseIfs; pElseIf; pElseIf = pElseIf->pNext )
            if( ! hb_csBlockNeverFallsThrough( pElseIf->value.asElseIf.pBody, fExitEnds ) )
               return HB_FALSE;
         return hb_csBlockNeverFallsThrough( pStmt->value.asIf.pElse, fExitEnds );
      }
      case HB_AST_DOCASE:
      {
         PHB_AST_NODE pCase;
         if( ! pStmt->value.asDoCase.pOtherwise )
            return HB_FALSE;
         for( pCase = pStmt->value.asDoCase.pCases; pCase; pCase = pCase->pNext )
            if( ! hb_csBlockNeverFallsThrough( pCase->value.asCase.pBody, fExitEnds ) )
               return HB_FALSE;
         return hb_csBlockNeverFallsThrough( pStmt->value.asDoCase.pOtherwise, fExitEnds );
      }
      case HB_AST_SWITCH:
      {
         PHB_AST_NODE pCase;
         if( ! pStmt->value.asSwitch.pDefault )
            return HB_FALSE;
         for( pCase = pStmt->value.asSwitch.pCases; pCase; pCase = pCase->pNext )
            if( pCase->value.asCase.pCondition &&
                ! hb_csBlockNeverFallsThrough( pCase->value.asCase.pBody, HB_FALSE ) )
               return HB_FALSE;
         return hb_csBlockNeverFallsThrough( pStmt->value.asSwitch.pDefault, HB_FALSE );
      }
      case HB_AST_DOWHILE:
      {
         PHB_EXPR pCond = pStmt->value.asWhile.pCondition;
         while( pCond &&
                ( pCond->ExprType == HB_ET_LIST || pCond->ExprType == HB_ET_ARGLIST ) &&
                pCond->value.asList.pExprList && ! pCond->value.asList.pExprList->pNext )
            pCond = pCond->value.asList.pExprList;
         return pCond && pCond->ExprType == HB_ET_LOGICAL && pCond->value.asLogical &&
                ! hb_csLoopBodyHasExit( pStmt->value.asWhile.pBody );
      }
      default:
         return HB_FALSE;
   }
}

static HB_BOOL hb_csBlockNeverFallsThrough( PHB_AST_NODE pBlock, HB_BOOL fExitEnds )
{
   PHB_AST_NODE pLast = hb_csBlockLastStmt( pBlock );
   return pLast && hb_csStmtNeverFallsThrough( pLast, fExitEnds );
}

/* The function-final RETURN Harbour requires but no path reaches, or NULL. */
static PHB_AST_NODE hb_csUnreachableFinalReturn( PHB_AST_NODE pBody )
{
   PHB_AST_NODE p, pPrev = NULL, pLast = NULL;
   for( p = hb_csBlockFirstStmt( pBody ); p; p = p->pNext )
   {
      if( p->type == HB_AST_COMMENT )
         continue;
      pPrev = pLast;
      pLast = p;
   }
   return pLast && pLast->type == HB_AST_RETURN && pPrev &&
          hb_csStmtNeverFallsThrough( pPrev, HB_FALSE ) ? pLast : NULL;
}

/* The routine-final RETURN the emitter leaves out: the one no path
   reaches, and in a routine that returns nothing the one that ends it,
   since a C# void method ends at its closing brace. */
static PHB_AST_NODE hb_csDroppedFinalReturn( PHB_AST_NODE pBody )
{
   PHB_AST_NODE p, pLast = NULL;
   PHB_AST_NODE pUnreachable = hb_csUnreachableFinalReturn( pBody );

   if( pUnreachable || ! s_fVoidFunc )
      return pUnreachable;
   for( p = hb_csBlockFirstStmt( pBody ); p; p = p->pNext )
      if( p->type != HB_AST_COMMENT )
         pLast = p;
   return pLast && pLast->type == HB_AST_RETURN ? pLast : NULL;
}

/* ---- Definite assignment: which LOCALs keep `= default` ----

   A LOCAL with no initialiser is NIL until it is assigned, and C# needs it
   assigned before it is read (CS0165), so the emitter wrote each one
   `T name = default;`. Where every read follows an assignment on every
   path a C# author writes `T name;`, and so does the emitter. This walks
   a routine's body as C#'s definite-assignment rules walk the C# emitted
   for it, and claims no more than they would:
   - an expression's reads are checked against the state before it, and
     its assignments count after it; one in the right operand of .AND. /
     .OR., in an IIF's branch or in a codeblock does not count;
   - `@x` is a read, as C# `ref` needs an assigned variable, and so is a
     compound assignment or ++ / --;
   - IF / ELSEIF / ELSE and DO CASE (an if/else chain) meet their
     branches, a missing ELSE / OTHERWISE being a branch that assigns
     nothing;
   - a loop, a SWITCH and a BEGIN SEQUENCE leave the state they found:
     their bodies may run partly or not at all; a FOR assigns its
     variable before its body, a FOR EACH its variable in its body, RECOVER
     USING its variable in RECOVER;
   - nothing after RETURN, BREAK, EXIT or LOOP is read on that path;
   - a codeblock reads where it is created, its parameters hiding the
     routine's names.
   A routine with anything it does not model (a macro, an alias given by
   an expression, a C# block) keeps every `= default`, and so does a local
   never read; `MEMVAR->x` and `FIELD->x` name no local. */

/* `MEMVAR->x`, `FIELD->x`, `alias->x`: a name no LOCAL can be, which the
   walks below pass (an alias given by an expression they do not model) */
static HB_BOOL hb_csIsNamedAliasVar( PHB_EXPR p )
{
   return p->ExprType == HB_ET_ALIASVAR && p->value.asAlias.pAlias &&
          p->value.asAlias.pAlias->ExprType == HB_ET_ALIAS &&
          p->value.asAlias.pVar && p->value.asAlias.pVar->ExprType == HB_ET_VARIABLE;
}

#define HB_CS_DA_MAX 256

typedef struct
{
   HB_BOOL       fDead;                    /* no path reaches here */
   unsigned char a[ HB_CS_DA_MAX ];        /* local i is definitely assigned */
} HB_CS_DASTATE;

static struct
{
   HB_BOOL       fActive;                  /* the routine being emitted was walked */
   HB_BOOL       fAbort;                   /* something not modelled: keep every default */
   int           iCount;
   const char *  aszName[ HB_CS_DA_MAX ];
   unsigned char aNeed[ HB_CS_DA_MAX ];    /* a read may come before an assignment */
   unsigned char aRead[ HB_CS_DA_MAX ];    /* read at all */
   PHB_CBVAR     apShadow[ 32 ];           /* the codeblocks a read stands in */
   int           iShadow;
} s_da;

static int hb_csDaIndex( const char * szName )
{
   int i;
   if( ! szName )
      return -1;
   for( i = 0; i < s_da.iShadow; i++ )
   {
      PHB_CBVAR pVar;
      for( pVar = s_da.apShadow[ i ]; pVar; pVar = pVar->pNext )
         if( pVar->szName && hb_stricmp( pVar->szName, szName ) == 0 )
            return -1;
   }
   for( i = 0; i < s_da.iCount; i++ )
      if( hb_stricmp( s_da.aszName[ i ], szName ) == 0 )
         return i;
   return -1;
}

static void hb_csDaRead( const char * szName, HB_CS_DASTATE * pS )
{
   int i = hb_csDaIndex( szName );
   if( i >= 0 )
   {
      s_da.aRead[ i ] = 1;
      if( ! pS->fDead && ! pS->a[ i ] )
         s_da.aNeed[ i ] = 1;
   }
}

static void hb_csDaAssign( const char * szName, HB_CS_DASTATE * pS )
{
   int i = hb_csDaIndex( szName );
   if( i >= 0 )
      pS->a[ i ] = 1;
}

static void hb_csDaMeet( HB_CS_DASTATE * pAcc, const HB_CS_DASTATE * pB )
{
   int i;
   if( pB->fDead )
      return;
   if( pAcc->fDead )
   {
      *pAcc = *pB;
      return;
   }
   for( i = 0; i < s_da.iCount; i++ )
      pAcc->a[ i ] &= pB->a[ i ];
}

static void hb_csDaReads( PHB_EXPR p, HB_CS_DASTATE * pS );

static void hb_csDaReadsList( PHB_EXPR p, HB_CS_DASTATE * pS )
{
   for( ; p; p = p->pNext )
      hb_csDaReads( p, pS );
}

/* Every variable an expression reads, checked against pS. */
static void hb_csDaReads( PHB_EXPR p, HB_CS_DASTATE * pS )
{
   if( ! p )
      return;
   switch( p->ExprType )
   {
      case HB_ET_NONE: case HB_ET_NIL: case HB_ET_NUMERIC: case HB_ET_DATE:
      case HB_ET_TIMESTAMP: case HB_ET_STRING: case HB_ET_LOGICAL:
      case HB_ET_SELF: case HB_ET_FUNREF: case HB_ET_FUNNAME:
         break;
      case HB_ET_VARIABLE:
      case HB_ET_VARREF:
         hb_csDaRead( p->value.asSymbol.name, pS );
         break;
      case HB_ET_REFERENCE:
         hb_csDaReads( p->value.asReference, pS );
         break;
      case HB_ET_CODEBLOCK:
         if( s_da.iShadow < ( int ) HB_SIZEOFARRAY( s_da.apShadow ) )
         {
            s_da.apShadow[ s_da.iShadow++ ] = p->value.asCodeblock.pLocals;
            hb_csDaReadsList( p->value.asCodeblock.pExprList, pS );
            s_da.iShadow--;
         }
         else
            s_da.fAbort = HB_TRUE;
         break;
      case HB_ET_ARRAY: case HB_ET_HASH: case HB_ET_IIF:
      case HB_ET_LIST: case HB_ET_ARGLIST:
         hb_csDaReadsList( p->value.asList.pExprList, pS );
         break;
      case HB_ET_ARRAYAT:
         hb_csDaReads( p->value.asList.pExprList, pS );
         hb_csDaReads( p->value.asList.pIndex, pS );
         break;
      case HB_ET_FUNCALL:
         hb_csDaReadsList( p->value.asFunCall.pParms, pS );
         break;
      case HB_ET_SEND:
         if( p->value.asMessage.pMessage )
            s_da.fAbort = HB_TRUE;            /* o:&( cName ) */
         hb_csDaReads( p->value.asMessage.pObject, pS );
         hb_csDaReadsList( p->value.asMessage.pParms, pS );
         break;
      case HB_ET_SETGET:
         hb_csDaReads( p->value.asSetGet.pVar, pS );
         hb_csDaReads( p->value.asSetGet.pExpr, pS );
         break;
      case HB_EO_ASSIGN:
         if( ! p->value.asOperator.pLeft ||
             p->value.asOperator.pLeft->ExprType != HB_ET_VARIABLE )
            hb_csDaReads( p->value.asOperator.pLeft, pS );
         hb_csDaReads( p->value.asOperator.pRight, pS );
         break;
      default:
         if( p->ExprType >= HB_EO_POSTINC && p->ExprType <= HB_EO_PREDEC )
         {
            hb_csDaReads( p->value.asOperator.pLeft, pS );
            hb_csDaReads( p->value.asOperator.pRight, pS );
         }
         else if( ! hb_csIsNamedAliasVar( p ) )
            s_da.fAbort = HB_TRUE;            /* a macro, an alias by expression, PUBLIC / PRIVATE */
         break;
   }
}

static void hb_csDaWrites( PHB_EXPR p, HB_CS_DASTATE * pS );

static void hb_csDaWritesList( PHB_EXPR p, HB_CS_DASTATE * pS )
{
   for( ; p; p = p->pNext )
      hb_csDaWrites( p, pS );
}

/* The variables an expression assigns on every path through it. */
static void hb_csDaWrites( PHB_EXPR p, HB_CS_DASTATE * pS )
{
   if( ! p )
      return;
   switch( p->ExprType )
   {
      case HB_EO_ASSIGN: case HB_EO_PLUSEQ: case HB_EO_MINUSEQ: case HB_EO_MULTEQ:
      case HB_EO_DIVEQ: case HB_EO_MODEQ: case HB_EO_EXPEQ:
         hb_csDaWrites( p->value.asOperator.pRight, pS );
         if( p->value.asOperator.pLeft &&
             p->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE )
            hb_csDaAssign( p->value.asOperator.pLeft->value.asSymbol.name, pS );
         else
            hb_csDaWrites( p->value.asOperator.pLeft, pS );
         break;
      case HB_EO_AND:
      case HB_EO_OR:
         hb_csDaWrites( p->value.asOperator.pLeft, pS );   /* the right may not run */
         break;
      case HB_ET_IIF:
         hb_csDaWrites( p->value.asList.pExprList, pS );   /* the condition alone */
         break;
      case HB_ET_ARRAY: case HB_ET_HASH: case HB_ET_LIST: case HB_ET_ARGLIST:
         hb_csDaWritesList( p->value.asList.pExprList, pS );
         break;
      case HB_ET_ARRAYAT:
         hb_csDaWrites( p->value.asList.pExprList, pS );
         hb_csDaWrites( p->value.asList.pIndex, pS );
         break;
      case HB_ET_FUNCALL:
         hb_csDaWritesList( p->value.asFunCall.pParms, pS );
         break;
      case HB_ET_SEND:
         hb_csDaWrites( p->value.asMessage.pObject, pS );
         hb_csDaWritesList( p->value.asMessage.pParms, pS );
         break;
      case HB_ET_REFERENCE:
         hb_csDaWrites( p->value.asReference, pS );
         break;
      default:
         if( p->ExprType >= HB_EO_POSTINC && p->ExprType <= HB_EO_PREDEC )
         {
            hb_csDaWrites( p->value.asOperator.pLeft, pS );
            hb_csDaWrites( p->value.asOperator.pRight, pS );
         }
         break;                               /* a codeblock assigns nothing here */
   }
}

static void hb_csDaExpr( PHB_EXPR p, HB_CS_DASTATE * pS )
{
   hb_csDaReads( p, pS );
   hb_csDaWrites( p, pS );
}

static void hb_csDaStmt( PHB_AST_NODE p, HB_CS_DASTATE * pS );

static void hb_csDaBlock( PHB_AST_NODE pBlock, HB_CS_DASTATE * pS )
{
   PHB_AST_NODE p;
   if( ! pBlock )
      return;
   if( pBlock->type != HB_AST_BLOCK )
   {
      hb_csDaStmt( pBlock, pS );
      return;
   }
   for( p = pBlock->value.asBlock.pFirst; p; p = p->pNext )
      hb_csDaStmt( p, pS );
}

static void hb_csDaStmt( PHB_AST_NODE p, HB_CS_DASTATE * pS )
{
   HB_CS_DASTATE acc, b;

   switch( p->type )
   {
      case HB_AST_LOCAL:
      case HB_AST_PRIVATE:
      case HB_AST_PUBLIC:
         hb_csDaExpr( p->value.asVar.pInit, pS );
         break;
      case HB_AST_STATIC: case HB_AST_MEMVAR: case HB_AST_FIELD:
      case HB_AST_PARAMETERS: case HB_AST_COMMENT: case HB_AST_PPDEFINE:
      case HB_AST_CLASSMETHOD:
         break;
      case HB_AST_BLOCK:
         hb_csDaBlock( p, pS );
         break;
      case HB_AST_EXPRSTMT:
         hb_csDaExpr( p->value.asExprStmt.pExpr, pS );
         break;
      case HB_AST_QOUT:
      case HB_AST_QQOUT:
         hb_csDaReadsList( p->value.asQOut.pExprList, pS );
         hb_csDaWritesList( p->value.asQOut.pExprList, pS );
         break;
      case HB_AST_RETURN:
         hb_csDaReads( p->value.asReturn.pExpr, pS );
         pS->fDead = HB_TRUE;
         break;
      case HB_AST_BREAK:
         hb_csDaReads( p->value.asBreak.pExpr, pS );
         pS->fDead = HB_TRUE;
         break;
      case HB_AST_EXIT:
      case HB_AST_LOOP:
         pS->fDead = HB_TRUE;
         break;
      case HB_AST_IF:
      {
         PHB_AST_NODE pE;
         hb_csDaExpr( p->value.asIf.pCondition, pS );
         acc = *pS;
         hb_csDaBlock( p->value.asIf.pThen, &acc );
         for( pE = p->value.asIf.pElseIfs; pE; pE = pE->pNext )
         {
            hb_csDaExpr( pE->value.asElseIf.pCondition, pS );
            b = *pS;
            hb_csDaBlock( pE->value.asElseIf.pBody, &b );
            hb_csDaMeet( &acc, &b );
         }
         b = *pS;
         hb_csDaBlock( p->value.asIf.pElse, &b );
         hb_csDaMeet( &acc, &b );
         *pS = acc;
         break;
      }
      case HB_AST_DOCASE:
      {
         PHB_AST_NODE pC;
         acc = *pS;
         acc.fDead = HB_TRUE;
         for( pC = p->value.asDoCase.pCases; pC; pC = pC->pNext )
         {
            hb_csDaExpr( pC->value.asCase.pCondition, pS );
            b = *pS;
            hb_csDaBlock( pC->value.asCase.pBody, &b );
            hb_csDaMeet( &acc, &b );
         }
         b = *pS;
         hb_csDaBlock( p->value.asDoCase.pOtherwise, &b );
         hb_csDaMeet( &acc, &b );
         *pS = acc;
         break;
      }
      case HB_AST_DOWHILE:
         hb_csDaExpr( p->value.asWhile.pCondition, pS );
         b = *pS;
         hb_csDaBlock( p->value.asWhile.pBody, &b );
         break;
      case HB_AST_FOR:
         hb_csDaExpr( p->value.asFor.pStart, pS );
         hb_csDaAssign( p->value.asFor.szVar, pS );
         hb_csDaExpr( p->value.asFor.pEnd, pS );
         hb_csDaReads( p->value.asFor.pStep, pS );
         b = *pS;
         hb_csDaBlock( p->value.asFor.pBody, &b );
         break;
      case HB_AST_FOREACH:
      {
         PHB_EXPR pVar = p->value.asForEach.pVar;
         hb_csDaExpr( p->value.asForEach.pEnum, pS );
         b = *pS;
         if( pVar && ( pVar->ExprType == HB_ET_ARGLIST || pVar->ExprType == HB_ET_LIST ) )
            pVar = pVar->value.asList.pExprList;
         if( pVar && ( pVar->ExprType == HB_ET_VARIABLE || pVar->ExprType == HB_ET_VARREF ) )
            hb_csDaAssign( pVar->value.asSymbol.name, &b );
         hb_csDaBlock( p->value.asForEach.pBody, &b );
         break;
      }
      case HB_AST_SWITCH:
      {
         PHB_AST_NODE pC;
         hb_csDaExpr( p->value.asSwitch.pSwitch, pS );
         for( pC = p->value.asSwitch.pCases; pC; pC = pC->pNext )
         {
            b = *pS;
            hb_csDaReads( pC->value.asCase.pCondition, &b );
            hb_csDaBlock( pC->value.asCase.pBody, &b );
         }
         b = *pS;
         hb_csDaBlock( p->value.asSwitch.pDefault, &b );
         break;
      }
      case HB_AST_BEGINSEQ:
         b = *pS;
         hb_csDaBlock( p->value.asSeq.pBody, &b );
         b = *pS;
         if( p->value.asSeq.szRecoverVar && p->value.asSeq.pRecover )
            hb_csDaAssign( p->value.asSeq.szRecoverVar, &b );
         hb_csDaBlock( p->value.asSeq.pRecover, &b );
         b = *pS;
         hb_csDaBlock( p->value.asSeq.pAlways, &b );
         break;
      case HB_AST_WITHOBJECT:
         hb_csDaReads( p->value.asWithObj.pObject, pS );
         hb_csDaBlock( p->value.asWithObj.pBody, pS );
         break;
      default:
         s_da.fAbort = HB_TRUE;               /* a C# block, or anything else */
         break;
   }
}

/* Walk a routine's body before it is emitted; its LOCALs ask
   hb_csDaNeedsDefault() while it is. */
static void hb_csDaAnalyse( PHB_AST_NODE pBody )
{
   PHB_AST_NODE p;
   HB_CS_DASTATE s;

   memset( &s_da, 0, sizeof( s_da ) );
   memset( &s, 0, sizeof( s ) );
   for( p = hb_csBlockFirstStmt( pBody ); p; p = p->pNext )
      if( p->type == HB_AST_LOCAL && p->value.asVar.szName &&
          ! p->value.asVar.pInit && ! p->value.asVar.fArrayDim )
      {
         if( s_da.iCount >= HB_CS_DA_MAX )
         {
            s_da.fAbort = HB_TRUE;
            break;
         }
         s_da.aszName[ s_da.iCount++ ] = p->value.asVar.szName;
      }
   if( ! s_da.fAbort && s_da.iCount )
      hb_csDaBlock( pBody, &s );
   s_da.iShadow = 0;
   s_da.fActive = HB_TRUE;
}

static HB_BOOL hb_csDaNeedsDefault( const char * szName )
{
   int i;
   if( ! s_da.fActive || s_da.fAbort )
      return HB_TRUE;
   i = hb_csDaIndex( szName );
   return i < 0 || s_da.aNeed[ i ] || ! s_da.aRead[ i ];
}

/* A SWITCH case body that already ends in a jump needs no `break;`. */
static HB_BOOL hb_csBlockEndsWithBreak( PHB_AST_NODE pBlock )
{
   return hb_csBlockNeverFallsThrough( pBlock, HB_TRUE );
}

/* The .hbx canonical spelling of szName, or NULL for a name the program
   owns. A contrib library's function the program defines itself is the
   program's: Harbour's linker takes a library member only for a symbol no
   object file defines, so EasiPOS's own FT_Elapsed, FileSize and Random
   (easiutil) win over hbnf's and hbct's — routed to the library class,
   their calls reached a stub that throws (test108). Core names keep their
   canon unconditionally; no program here redefines one. */
static const char * hb_csHbxCanon( const char * szName )
{
   const char * szCanon = hb_hbxCanonLookup( szName );

   if( szCanon && hb_hbxCanonLibrary( szCanon ) && s_pRefTab &&
       hb_refTabIsDefinedFunc( s_pRefTab, szName ) )
      return NULL;
   return szCanon;
}

/* The hbfuncs.tab namespace prefix for szName, or NULL for a name the
   program defines. hbfuncs.tab gives a name the HbRuntime prefix
   whenever HbRuntime declares a method of that name, and HbRuntime
   once carried placeholders for EasiPOS's own functions: all 9,060
   calls to shared/flags.prg's GetFlag emitted as HbRuntime.GETFLAG,
   which returned NIL. The program's definition wins here for the reason
   it wins over a contrib .hbx name (hb_csHbxCanon): Harbour's linker
   takes a library function only when nothing in the program defines
   it (test109). */
static const char * hb_csFuncTabPrefix( const char * szName )
{
   if( s_pRefTab && hb_refTabIsDefinedFunc( s_pRefTab, szName ) )
      return NULL;
   return hb_funcTabPrefix( szName );
}

/* ---- Where a LOCAL is declared ----

   Harbour declares every LOCAL at the top of its routine. A C# author
   declares a variable in the innermost block that holds all its uses,
   just before the first, and the emitter does where the C# runs the
   same (hb_csScopeAnalyse):
   - a LOCAL whose uses are all in one inner block is declared there,
     before the first statement that uses it. A loop's body is a new C#
     scope on every pass, where Harbour's variable keeps its value, so a
     LOCAL goes into a loop only when nothing carries from one pass to the
     next (C# sees it assigned before every read there, s_da, or its
     declaration is its first assignment) and no codeblock uses it (each
     pass would capture its own). Its initialiser is absent or a constant
     (a literal, an array or hash of them), whose value does not depend
     on when it is made;
   - when that first statement assigns it and the value does not read it,
     the two are one statement (`string cName = GetName();`,
     hb_csEmitJoined), at the routine's own level too;
   - a FOR's counter that nothing outside the loop uses is declared in its
     header (`for (long i = 1; …)`);
   - a FOR EACH variable that nothing outside the loop uses is the
     foreach's own (`foreach (string cLine in …)`), or, where the body
     assigns it, declared from the element at the top of the body.
   A routine with anything the walk does not model (a macro, an alias
   given by an expression, a C# block) keeps every declaration at the
   top. */

#define HB_CS_SC_MAX      256
#define HB_CS_SC_DEPTH    48

#define HB_CS_SC_TOP      0   /* at the routine's top */
#define HB_CS_SC_BLOCK    1   /* in pBlock, before pFirst */
#define HB_CS_SC_FOR      2   /* in the header of the FOR pFirst */
#define HB_CS_SC_FOREACH  3   /* by the FOR EACH pFirst */

#define HB_CS_SC_NAMES    0   /* hb_csScFind: any mention */
#define HB_CS_SC_WRITES   1   /* hb_csScFind: what may change it */

typedef struct
{
   const char *  szName;
   PHB_AST_NODE  pLocal;                     /* its LOCAL statement */
   int           iUses;
   int           iDepth;                     /* levels whose block every use shares */
   int           iStmtDepth;                 /* levels whose statement every use shares */
   PHB_AST_NODE  apBlock[ HB_CS_SC_DEPTH ];  /* the first use's blocks, the body first */
   PHB_AST_NODE  apStmt[ HB_CS_SC_DEPTH ];   /* the statement of each that holds it */
   unsigned char afLoop[ HB_CS_SC_DEPTH ];   /* that block is a loop's body */
   HB_BOOL       fBlockUse;                  /* a codeblock uses it */
   int           iKind;                      /* HB_CS_SC_* */
   HB_BOOL       fJoin;                      /* pFirst assigns it */
   PHB_AST_NODE  pBlock;
   PHB_AST_NODE  pFirst;
} HB_CS_SCVAR;

static struct
{
   HB_BOOL       fActive;                    /* the routine being emitted was walked */
   HB_BOOL       fAbort;                     /* something not modelled: all at the top */
   int           iCount;
   int           iTop;                       /* the walk's levels */
   PHB_AST_NODE  apBlock[ HB_CS_SC_DEPTH ];
   PHB_AST_NODE  apStmt[ HB_CS_SC_DEPTH ];
   unsigned char afLoop[ HB_CS_SC_DEPTH ];
   PHB_CBVAR     apShadow[ 32 ];             /* the codeblocks a use stands in */
   int           iShadow;
   HB_CS_SCVAR   aVar[ HB_CS_SC_MAX ];
} s_sc;

/* Whether C# may see szName read before it is assigned (s_da) */
static HB_BOOL hb_csDaReadsFirst( const char * szName )
{
   int i;
   if( ! s_da.fActive || s_da.fAbort )
      return HB_TRUE;
   i = hb_csDaIndex( szName );
   return i < 0 || s_da.aNeed[ i ];
}

static int hb_csScIndex( const char * szName )
{
   int i;
   if( ! szName )
      return -1;
   for( i = 0; i < s_sc.iShadow; i++ )
   {
      PHB_CBVAR pVar;
      for( pVar = s_sc.apShadow[ i ]; pVar; pVar = pVar->pNext )
         if( pVar->szName && hb_stricmp( pVar->szName, szName ) == 0 )
            return -1;
   }
   for( i = 0; i < s_sc.iCount; i++ )
      if( hb_stricmp( s_sc.aVar[ i ].szName, szName ) == 0 )
         return i;
   return -1;
}

/* A use of szName where the walk stands */
static void hb_csScUse( const char * szName )
{
   int i = hb_csScIndex( szName );
   HB_CS_SCVAR * pV;
   int d;

   if( i < 0 )
      return;
   pV = &s_sc.aVar[ i ];
   if( s_sc.iShadow > 0 )
      pV->fBlockUse = HB_TRUE;
   if( pV->iUses++ == 0 )
   {
      for( d = 0; d < s_sc.iTop; d++ )
      {
         pV->apBlock[ d ] = s_sc.apBlock[ d ];
         pV->apStmt[ d ] = s_sc.apStmt[ d ];
         pV->afLoop[ d ] = s_sc.afLoop[ d ];
      }
      pV->iDepth = pV->iStmtDepth = s_sc.iTop;
      return;
   }
   for( d = 0; d < pV->iDepth && d < s_sc.iTop &&
               pV->apBlock[ d ] == s_sc.apBlock[ d ]; d++ )
      ;
   pV->iDepth = d;
   for( d = 0; d < pV->iStmtDepth && d < pV->iDepth &&
               pV->apStmt[ d ] == s_sc.apStmt[ d ]; d++ )
      ;
   pV->iStmtDepth = d;
}

static void hb_csScExpr( PHB_EXPR p );

static void hb_csScExprList( PHB_EXPR p )
{
   for( ; p; p = p->pNext )
      hb_csScExpr( p );
}

/* Every variable an expression names, a use where the walk stands */
static void hb_csScExpr( PHB_EXPR p )
{
   if( ! p || s_sc.fAbort )
      return;
   switch( p->ExprType )
   {
      case HB_ET_NONE: case HB_ET_NIL: case HB_ET_NUMERIC: case HB_ET_DATE:
      case HB_ET_TIMESTAMP: case HB_ET_STRING: case HB_ET_LOGICAL:
      case HB_ET_SELF: case HB_ET_FUNREF: case HB_ET_FUNNAME:
         break;
      case HB_ET_VARIABLE:
      case HB_ET_VARREF:
         hb_csScUse( p->value.asSymbol.name );
         break;
      case HB_ET_REFERENCE:
         hb_csScExpr( p->value.asReference );
         break;
      case HB_ET_CODEBLOCK:
         if( s_sc.iShadow < ( int ) HB_SIZEOFARRAY( s_sc.apShadow ) )
         {
            s_sc.apShadow[ s_sc.iShadow++ ] = p->value.asCodeblock.pLocals;
            hb_csScExprList( p->value.asCodeblock.pExprList );
            s_sc.iShadow--;
         }
         else
            s_sc.fAbort = HB_TRUE;
         break;
      case HB_ET_ARRAY: case HB_ET_HASH: case HB_ET_IIF:
      case HB_ET_LIST: case HB_ET_ARGLIST:
         hb_csScExprList( p->value.asList.pExprList );
         break;
      case HB_ET_ARRAYAT:
         hb_csScExpr( p->value.asList.pExprList );
         hb_csScExpr( p->value.asList.pIndex );
         break;
      case HB_ET_FUNCALL:
         if( p->value.asFunCall.pFunName &&
             p->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME )
            hb_csScExpr( p->value.asFunCall.pFunName );
         hb_csScExprList( p->value.asFunCall.pParms );
         break;
      case HB_ET_SEND:
         if( p->value.asMessage.pMessage )
            s_sc.fAbort = HB_TRUE;            /* o:&( cName ) */
         hb_csScExpr( p->value.asMessage.pObject );
         hb_csScExprList( p->value.asMessage.pParms );
         break;
      case HB_ET_SETGET:
         hb_csScExpr( p->value.asSetGet.pVar );
         hb_csScExpr( p->value.asSetGet.pExpr );
         break;
      default:
         if( p->ExprType >= HB_EO_POSTINC && p->ExprType <= HB_EO_PREDEC )
         {
            hb_csScExpr( p->value.asOperator.pLeft );
            hb_csScExpr( p->value.asOperator.pRight );
         }
         else if( ! hb_csIsNamedAliasVar( p ) )
            s_sc.fAbort = HB_TRUE;            /* a macro, an alias by expression, PUBLIC / PRIVATE */
         break;
   }
}

/* A FOR EACH's one variable, NULL for several or none */
static const char * hb_csScEachVar( PHB_AST_NODE p )
{
   PHB_EXPR pVar = p->value.asForEach.pVar;
   if( pVar && ( pVar->ExprType == HB_ET_ARGLIST || pVar->ExprType == HB_ET_LIST ) )
   {
      if( pVar->value.asList.pExprList && pVar->value.asList.pExprList->pNext )
         return NULL;
      pVar = pVar->value.asList.pExprList;
   }
   if( pVar && ( pVar->ExprType == HB_ET_VARIABLE || pVar->ExprType == HB_ET_VARREF ) )
      return pVar->value.asSymbol.name;
   return NULL;
}

static void hb_csScStmt( PHB_AST_NODE p );

/* A body one level down, a BLOCK or a lone statement; fLoop for a loop's.
   A FOR EACH's variable (szEachVar) is used at the top of its body. */
static void hb_csScBlock( PHB_AST_NODE pBlock, HB_BOOL fLoop,
                          PHB_AST_NODE pForEach, const char * szEachVar )
{
   PHB_AST_NODE p;
   int iLevel;

   if( ! pBlock || s_sc.fAbort )
      return;
   if( s_sc.iTop >= HB_CS_SC_DEPTH )
   {
      s_sc.fAbort = HB_TRUE;
      return;
   }
   iLevel = s_sc.iTop++;
   s_sc.apBlock[ iLevel ] = pBlock;
   s_sc.afLoop[ iLevel ] = ( unsigned char ) fLoop;
   if( szEachVar )
   {
      s_sc.apStmt[ iLevel ] = pForEach;
      hb_csScUse( szEachVar );
   }
   if( pBlock->type != HB_AST_BLOCK )
   {
      s_sc.apStmt[ iLevel ] = pBlock;
      hb_csScStmt( pBlock );
   }
   else
      for( p = pBlock->value.asBlock.pFirst; p && ! s_sc.fAbort; p = p->pNext )
      {
         s_sc.apStmt[ iLevel ] = p;
         hb_csScStmt( p );
      }
   s_sc.iTop--;
}

static void hb_csScStmt( PHB_AST_NODE p )
{
   PHB_AST_NODE pC;

   switch( p->type )
   {
      case HB_AST_LOCAL:
      case HB_AST_PRIVATE:
      case HB_AST_PUBLIC:
         hb_csScExpr( p->value.asVar.pInit );
         break;
      case HB_AST_STATIC: case HB_AST_MEMVAR: case HB_AST_FIELD:
      case HB_AST_PARAMETERS: case HB_AST_COMMENT: case HB_AST_PPDEFINE:
      case HB_AST_CLASSMETHOD: case HB_AST_EXIT: case HB_AST_LOOP:
         break;
      case HB_AST_BLOCK:
         hb_csScBlock( p, HB_FALSE, NULL, NULL );
         break;
      case HB_AST_EXPRSTMT:
         hb_csScExpr( p->value.asExprStmt.pExpr );
         break;
      case HB_AST_QOUT:
      case HB_AST_QQOUT:
         hb_csScExprList( p->value.asQOut.pExprList );
         break;
      case HB_AST_RETURN:
         hb_csScExpr( p->value.asReturn.pExpr );
         break;
      case HB_AST_BREAK:
         hb_csScExpr( p->value.asBreak.pExpr );
         break;
      case HB_AST_IF:
         hb_csScExpr( p->value.asIf.pCondition );
         hb_csScBlock( p->value.asIf.pThen, HB_FALSE, NULL, NULL );
         for( pC = p->value.asIf.pElseIfs; pC; pC = pC->pNext )
         {
            hb_csScExpr( pC->value.asElseIf.pCondition );
            hb_csScBlock( pC->value.asElseIf.pBody, HB_FALSE, NULL, NULL );
         }
         hb_csScBlock( p->value.asIf.pElse, HB_FALSE, NULL, NULL );
         break;
      case HB_AST_DOCASE:
         for( pC = p->value.asDoCase.pCases; pC; pC = pC->pNext )
         {
            hb_csScExpr( pC->value.asCase.pCondition );
            hb_csScBlock( pC->value.asCase.pBody, HB_FALSE, NULL, NULL );
         }
         hb_csScBlock( p->value.asDoCase.pOtherwise, HB_FALSE, NULL, NULL );
         break;
      case HB_AST_DOWHILE:
         hb_csScExpr( p->value.asWhile.pCondition );
         hb_csScBlock( p->value.asWhile.pBody, HB_TRUE, NULL, NULL );
         break;
      case HB_AST_FOR:
         hb_csScExpr( p->value.asFor.pStart );
         hb_csScUse( p->value.asFor.szVar );
         hb_csScExpr( p->value.asFor.pEnd );
         hb_csScExpr( p->value.asFor.pStep );
         hb_csScBlock( p->value.asFor.pBody, HB_TRUE, NULL, NULL );
         break;
      case HB_AST_FOREACH:
      {
         const char * szVar = hb_csScEachVar( p );
         hb_csScExpr( p->value.asForEach.pEnum );
         if( szVar && p->value.asForEach.pBody )
            hb_csScBlock( p->value.asForEach.pBody, HB_TRUE, p, szVar );
         else
         {
            hb_csScExpr( p->value.asForEach.pVar );
            hb_csScBlock( p->value.asForEach.pBody, HB_TRUE, NULL, NULL );
         }
         break;
      }
      case HB_AST_SWITCH:
         hb_csScExpr( p->value.asSwitch.pSwitch );
         for( pC = p->value.asSwitch.pCases; pC; pC = pC->pNext )
         {
            hb_csScExpr( pC->value.asCase.pCondition );
            hb_csScBlock( pC->value.asCase.pBody, HB_FALSE, NULL, NULL );
         }
         hb_csScBlock( p->value.asSwitch.pDefault, HB_FALSE, NULL, NULL );
         break;
      case HB_AST_BEGINSEQ:
         hb_csScBlock( p->value.asSeq.pBody, HB_FALSE, NULL, NULL );
         if( p->value.asSeq.szRecoverVar )
            hb_csScUse( p->value.asSeq.szRecoverVar );   /* the catch assigns it */
         hb_csScBlock( p->value.asSeq.pRecover, HB_FALSE, NULL, NULL );
         hb_csScBlock( p->value.asSeq.pAlways, HB_FALSE, NULL, NULL );
         break;
      case HB_AST_WITHOBJECT:
         hb_csScExpr( p->value.asWithObj.pObject );
         hb_csScBlock( p->value.asWithObj.pBody, HB_FALSE, NULL, NULL );
         break;
      default:
         s_sc.fAbort = HB_TRUE;               /* a C# block, or anything else */
         break;
   }
}

static HB_BOOL hb_csScIsName( PHB_EXPR p, const char * szName )
{
   return p && ( p->ExprType == HB_ET_VARIABLE || p->ExprType == HB_ET_VARREF ) &&
          p->value.asSymbol.name && hb_stricmp( p->value.asSymbol.name, szName ) == 0;
}

static HB_BOOL hb_csScFind( PHB_EXPR p, const char * szName, int iMode );

static HB_BOOL hb_csScFindList( PHB_EXPR p, const char * szName, int iMode )
{
   for( ; p; p = p->pNext )
      if( hb_csScFind( p, szName, iMode ) )
         return HB_TRUE;
   return HB_FALSE;
}

/* Whether pExpr mentions szName (HB_CS_SC_NAMES) or may change it
   (HB_CS_SC_WRITES: an assignment, ++ / --, `@name` passed on); what is
   not modelled answers yes */
static HB_BOOL hb_csScFind( PHB_EXPR p, const char * szName, int iMode )
{
   if( ! p )
      return HB_FALSE;
   switch( p->ExprType )
   {
      case HB_ET_NONE: case HB_ET_NIL: case HB_ET_NUMERIC: case HB_ET_DATE:
      case HB_ET_TIMESTAMP: case HB_ET_STRING: case HB_ET_LOGICAL:
      case HB_ET_SELF: case HB_ET_FUNREF: case HB_ET_FUNNAME:
         return HB_FALSE;
      case HB_ET_VARIABLE:
         return iMode == HB_CS_SC_NAMES && hb_csScIsName( p, szName );
      case HB_ET_VARREF:
         return hb_csScIsName( p, szName );
      case HB_ET_REFERENCE:
         return ( iMode == HB_CS_SC_WRITES && hb_csScIsName( p->value.asReference, szName ) ) ||
                hb_csScFind( p->value.asReference, szName, iMode );
      case HB_ET_CODEBLOCK:
         return hb_csScFindList( p->value.asCodeblock.pExprList, szName, iMode );
      case HB_ET_ARRAY: case HB_ET_HASH: case HB_ET_IIF:
      case HB_ET_LIST: case HB_ET_ARGLIST:
         return hb_csScFindList( p->value.asList.pExprList, szName, iMode );
      case HB_ET_ARRAYAT:
         return hb_csScFind( p->value.asList.pExprList, szName, iMode ) ||
                hb_csScFind( p->value.asList.pIndex, szName, iMode );
      case HB_ET_FUNCALL:
         return ( p->value.asFunCall.pFunName &&
                  p->value.asFunCall.pFunName->ExprType != HB_ET_FUNNAME ) ||
                hb_csScFindList( p->value.asFunCall.pParms, szName, iMode );
      case HB_ET_SEND:
         return p->value.asMessage.pMessage != NULL ||
                hb_csScFind( p->value.asMessage.pObject, szName, iMode ) ||
                hb_csScFindList( p->value.asMessage.pParms, szName, iMode );
      case HB_ET_SETGET:
         return hb_csScFind( p->value.asSetGet.pVar, szName, iMode ) ||
                hb_csScFind( p->value.asSetGet.pExpr, szName, iMode );
      default:
         if( p->ExprType >= HB_EO_POSTINC && p->ExprType <= HB_EO_PREDEC )
         {
            if( iMode == HB_CS_SC_WRITES &&
                ( p->ExprType <= HB_EO_EXPEQ || p->ExprType >= HB_EO_PREINC ) &&
                hb_csScIsName( p->value.asOperator.pLeft, szName ) )
               return HB_TRUE;
            return hb_csScFind( p->value.asOperator.pLeft, szName, iMode ) ||
                   hb_csScFind( p->value.asOperator.pRight, szName, iMode );
         }
         return ! hb_csIsNamedAliasVar( p );
   }
}

static HB_BOOL hb_csScFindStmt( PHB_AST_NODE p, const char * szName, int iMode );

static HB_BOOL hb_csScFindBlock( PHB_AST_NODE pBlock, const char * szName, int iMode )
{
   PHB_AST_NODE p;
   if( ! pBlock )
      return HB_FALSE;
   if( pBlock->type != HB_AST_BLOCK )
      return hb_csScFindStmt( pBlock, szName, iMode );
   for( p = pBlock->value.asBlock.pFirst; p; p = p->pNext )
      if( hb_csScFindStmt( p, szName, iMode ) )
         return HB_TRUE;
   return HB_FALSE;
}

/* hb_csScFind over a statement and what it holds */
static HB_BOOL hb_csScFindStmt( PHB_AST_NODE p, const char * szName, int iMode )
{
   PHB_AST_NODE pC;

   switch( p->type )
   {
      case HB_AST_LOCAL: case HB_AST_PRIVATE: case HB_AST_PUBLIC:
         return hb_csScFind( p->value.asVar.pInit, szName, iMode );
      case HB_AST_STATIC: case HB_AST_MEMVAR: case HB_AST_FIELD:
      case HB_AST_PARAMETERS: case HB_AST_COMMENT: case HB_AST_PPDEFINE:
      case HB_AST_CLASSMETHOD: case HB_AST_EXIT: case HB_AST_LOOP:
         return HB_FALSE;
      case HB_AST_BLOCK:
         return hb_csScFindBlock( p, szName, iMode );
      case HB_AST_EXPRSTMT:
         return hb_csScFind( p->value.asExprStmt.pExpr, szName, iMode );
      case HB_AST_QOUT: case HB_AST_QQOUT:
         return hb_csScFindList( p->value.asQOut.pExprList, szName, iMode );
      case HB_AST_RETURN:
         return hb_csScFind( p->value.asReturn.pExpr, szName, iMode );
      case HB_AST_BREAK:
         return hb_csScFind( p->value.asBreak.pExpr, szName, iMode );
      case HB_AST_IF:
         if( hb_csScFind( p->value.asIf.pCondition, szName, iMode ) ||
             hb_csScFindBlock( p->value.asIf.pThen, szName, iMode ) ||
             hb_csScFindBlock( p->value.asIf.pElse, szName, iMode ) )
            return HB_TRUE;
         for( pC = p->value.asIf.pElseIfs; pC; pC = pC->pNext )
            if( hb_csScFind( pC->value.asElseIf.pCondition, szName, iMode ) ||
                hb_csScFindBlock( pC->value.asElseIf.pBody, szName, iMode ) )
               return HB_TRUE;
         return HB_FALSE;
      case HB_AST_DOCASE:
         for( pC = p->value.asDoCase.pCases; pC; pC = pC->pNext )
            if( hb_csScFind( pC->value.asCase.pCondition, szName, iMode ) ||
                hb_csScFindBlock( pC->value.asCase.pBody, szName, iMode ) )
               return HB_TRUE;
         return hb_csScFindBlock( p->value.asDoCase.pOtherwise, szName, iMode );
      case HB_AST_DOWHILE:
         return hb_csScFind( p->value.asWhile.pCondition, szName, iMode ) ||
                hb_csScFindBlock( p->value.asWhile.pBody, szName, iMode );
      case HB_AST_FOR:
         return ( p->value.asFor.szVar && hb_stricmp( p->value.asFor.szVar, szName ) == 0 ) ||
                hb_csScFind( p->value.asFor.pStart, szName, iMode ) ||
                hb_csScFind( p->value.asFor.pEnd, szName, iMode ) ||
                hb_csScFind( p->value.asFor.pStep, szName, iMode ) ||
                hb_csScFindBlock( p->value.asFor.pBody, szName, iMode );
      case HB_AST_FOREACH:
         return hb_csScFind( p->value.asForEach.pVar, szName, HB_CS_SC_NAMES ) ||
                hb_csScFind( p->value.asForEach.pEnum, szName, iMode ) ||
                hb_csScFindBlock( p->value.asForEach.pBody, szName, iMode );
      case HB_AST_SWITCH:
         if( hb_csScFind( p->value.asSwitch.pSwitch, szName, iMode ) )
            return HB_TRUE;
         for( pC = p->value.asSwitch.pCases; pC; pC = pC->pNext )
            if( hb_csScFind( pC->value.asCase.pCondition, szName, iMode ) ||
                hb_csScFindBlock( pC->value.asCase.pBody, szName, iMode ) )
               return HB_TRUE;
         return hb_csScFindBlock( p->value.asSwitch.pDefault, szName, iMode );
      case HB_AST_BEGINSEQ:
         return ( p->value.asSeq.szRecoverVar &&
                  hb_stricmp( p->value.asSeq.szRecoverVar, szName ) == 0 ) ||
                hb_csScFindBlock( p->value.asSeq.pBody, szName, iMode ) ||
                hb_csScFindBlock( p->value.asSeq.pRecover, szName, iMode ) ||
                hb_csScFindBlock( p->value.asSeq.pAlways, szName, iMode );
      case HB_AST_WITHOBJECT:
         return hb_csScFind( p->value.asWithObj.pObject, szName, iMode ) ||
                hb_csScFindBlock( p->value.asWithObj.pBody, szName, iMode );
      default:
         return HB_TRUE;
   }
}

/* An initialiser whose value does not depend on when it is made: a
   literal, an array or hash of them */
static HB_BOOL hb_csScConstant( PHB_EXPR p )
{
   PHB_EXPR pItem;

   if( ! p )
      return HB_TRUE;
   switch( p->ExprType )
   {
      case HB_ET_NIL: case HB_ET_NUMERIC: case HB_ET_DATE: case HB_ET_TIMESTAMP:
      case HB_ET_STRING: case HB_ET_LOGICAL:
         return HB_TRUE;
      case HB_ET_ARRAY: case HB_ET_HASH:
         for( pItem = p->value.asList.pExprList; pItem; pItem = pItem->pNext )
            if( ! hb_csScConstant( pItem ) )
               return HB_FALSE;
         return HB_TRUE;
      case HB_EO_NEGATE:
         return hb_csScConstant( p->value.asOperator.pLeft );
      default:
         return HB_FALSE;
   }
}

/* Whether pStmt is `szName := value`, the value not reading it */
static HB_BOOL hb_csScAssigns( PHB_AST_NODE pStmt, const char * szName )
{
   PHB_EXPR p;

   if( pStmt->type != HB_AST_EXPRSTMT )
      return HB_FALSE;
   p = pStmt->value.asExprStmt.pExpr;
   return p && p->ExprType == HB_EO_ASSIGN &&
          hb_csScIsName( p->value.asOperator.pLeft, szName ) &&
          p->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE &&
          ! hb_csScFind( p->value.asOperator.pRight, szName, HB_CS_SC_NAMES );
}

/* Where pV is declared, from its uses (the rules above) */
static void hb_csScDecide( HB_CS_SCVAR * pV )
{
   PHB_EXPR     pInit = pV->pLocal->value.asVar.pInit;
   PHB_AST_NODE pT, pF;
   HB_BOOL      fCross = HB_FALSE;
   int          d, i;

   pV->iKind = HB_CS_SC_TOP;
   if( ! pV->iUses || pV->pLocal->value.asVar.fArrayDim || ! hb_csScConstant( pInit ) )
      return;
   d = pV->iDepth - 1;
   pT = pV->apBlock[ d ];
   pF = pV->apStmt[ d ];
   for( i = 1; i <= d; i++ )
      if( pV->afLoop[ i ] )
         fCross = HB_TRUE;

   /* a FOR's counter that nothing outside the loop uses */
   if( pF->type == HB_AST_FOR && pF->value.asFor.szVar &&
       hb_stricmp( pF->value.asFor.szVar, pV->szName ) == 0 &&
       pV->iStmtDepth >= pV->iDepth &&
       ! hb_csScFind( pF->value.asFor.pStart, pV->szName, HB_CS_SC_NAMES ) &&
       ! ( fCross && pV->fBlockUse ) )
   {
      pV->iKind = HB_CS_SC_FOR;
      pV->pFirst = pF;
      return;
   }
   if( d == 0 )
   {
      /* at the routine's own level: declared by its first assignment */
      if( hb_csScAssigns( pF, pV->szName ) )
      {
         pV->iKind = HB_CS_SC_BLOCK;
         pV->fJoin = HB_TRUE;
         pV->pBlock = pT;
         pV->pFirst = pF;
      }
      return;
   }

   /* a FOR EACH's variable that nothing outside the loop uses (the loop
      is then its first use, standing at the top of the body) */
   if( pF->type == HB_AST_FOREACH && pT == pF->value.asForEach.pBody )
   {
      const char * szEach = hb_csScEachVar( pF );
      if( szEach && hb_stricmp( szEach, pV->szName ) == 0 && ! pV->fBlockUse )
      {
         pV->iKind = HB_CS_SC_FOREACH;
         pV->pFirst = pF;
      }
      return;
   }

   pV->fJoin = hb_csScAssigns( pF, pV->szName );
   if( fCross && ( pV->fBlockUse ||
                   ( ! pV->fJoin && ( pInit || hb_csDaReadsFirst( pV->szName ) ) ) ) )
   {
      pV->fJoin = HB_FALSE;
      return;
   }
   pV->iKind = HB_CS_SC_BLOCK;
   pV->pBlock = pT;
   pV->pFirst = pF;
}

/* Walk a routine's body before it is emitted, after hb_csDaAnalyse(): its
   LOCALs ask where they are declared while it is (s_sc). */
static void hb_csScopeAnalyse( PHB_AST_NODE pBody )
{
   PHB_AST_NODE p;
   int i;

   s_sc.fAbort = s_da.fAbort;
   s_sc.iCount = s_sc.iTop = s_sc.iShadow = 0;
   for( p = hb_csBlockFirstStmt( pBody ); p && ! s_sc.fAbort; p = p->pNext )
      if( p->type == HB_AST_LOCAL && p->value.asVar.szName )
      {
         HB_CS_SCVAR * pV;
         if( s_sc.iCount >= HB_CS_SC_MAX )
         {
            s_sc.fAbort = HB_TRUE;
            break;
         }
         pV = &s_sc.aVar[ s_sc.iCount++ ];
         memset( pV, 0, sizeof( *pV ) );
         pV->szName = p->value.asVar.szName;
         pV->pLocal = p;
      }
   if( ! s_sc.fAbort && s_sc.iCount )
      hb_csScBlock( pBody, HB_FALSE, NULL, NULL );
   s_sc.iShadow = 0;
   for( i = 0; i < s_sc.iCount; i++ )
   {
      if( s_sc.fAbort )
         s_sc.aVar[ i ].iKind = HB_CS_SC_TOP;
      else
         hb_csScDecide( &s_sc.aVar[ i ] );
   }
   s_sc.fActive = HB_TRUE;
}

/* The LOCAL pLocal's placement, NULL when it is at the top */
static HB_CS_SCVAR * hb_csScMoved( PHB_AST_NODE pLocal )
{
   int i;
   if( ! s_sc.fActive )
      return NULL;
   for( i = 0; i < s_sc.iCount; i++ )
      if( s_sc.aVar[ i ].pLocal == pLocal )
         return s_sc.aVar[ i ].iKind == HB_CS_SC_TOP ? NULL : &s_sc.aVar[ i ];
   return NULL;
}

/* The LOCAL szName when pNode, a FOR or FOR EACH, declares it (iKind) */
static HB_CS_SCVAR * hb_csScDeclaredBy( PHB_AST_NODE pNode, const char * szName, int iKind )
{
   int i;
   if( ! s_sc.fActive || ! szName )
      return NULL;
   for( i = 0; i < s_sc.iCount; i++ )
      if( s_sc.aVar[ i ].iKind == iKind && s_sc.aVar[ i ].pFirst == pNode &&
          hb_stricmp( s_sc.aVar[ i ].szName, szName ) == 0 )
         return &s_sc.aVar[ i ];
   return NULL;
}

/* A LOCAL's Harbour type: the propagated one, else what its name and
   initialiser say */
static const char * hb_csLocalDeclType( PHB_AST_NODE pNode )
{
   if( pNode->value.asVar.szAlias )
      return pNode->value.asVar.szAlias;
   return hb_astInferType( pNode->value.asVar.szName, pNode->value.asVar.pInit );
}

/* A LOCAL's declaration, at its LOCAL statement or where it is first used
   (hb_csScopeAnalyse) */
static void hb_csEmitLocalDecl( PHB_AST_NODE pNode, FILE * yyc, int iIndent )
{
   const char * szType = hb_csLocalDeclType( pNode );

   /* Record the local's real type for the ref-shim decision. */
   hb_csLocalTypeSet( pNode->value.asVar.szName, szType );

   /* `LOCAL name[dim1][dim2]...` — emitted by the grammar
      as an HB_AST_LOCAL with fArrayDim + pInit = ARGLIST of
      dims. HbRuntime.Array() allocates every dimension, as
      Harbour does. Same shape as the file-scope STATIC
      fArrayDim branch above. */
   if( pNode->value.asVar.fArrayDim &&
       pNode->value.asVar.pInit &&
       ( pNode->value.asVar.pInit->ExprType == HB_ET_ARGLIST ||
         pNode->value.asVar.pInit->ExprType == HB_ET_LIST ) )
   {
      PHB_EXPR pDim =
         pNode->value.asVar.pInit->value.asList.pExprList;
      hb_csEmitIndent( yyc, iIndent );
      /* `LOCAL acNames[ n ]`: one dimension of a typed list is that list */
      if( pDim && ! pDim->pNext && hb_astIsTypedList( szType ) &&
          ! hb_astIsArrayType( hb_astArrayElemType( szType ) ) )
      {
         fprintf( yyc, "%s %s = ArrayOf<%s>(", hb_csTypeMap( szType ),
                  pNode->value.asVar.szName, hb_csTypeMap( hb_astArrayElemType( szType ) ) );
         hb_csEmitExpr( pDim, yyc, HB_FALSE );
         fprintf( yyc, ");\n" );
         return;
      }
      fprintf( yyc, "List<dynamic> %s = ", pNode->value.asVar.szName );
      hb_csEmitArrayNew( pDim, yyc );
      fprintf( yyc, ";\n" );
      return;
   }

   if( pNode->value.asVar.pInit )
   {
      /* Check if init is ClassName():New() constructor pattern */
      const char * szCtor = hb_csIsConstructor( pNode->value.asVar.pInit );
      if( szCtor )
         szType = szCtor;

      /* Type name = value; */
      hb_csEmitIndent( yyc, iIndent );
      /* Codeblock initializers need explicit Func<> type */
      if( pNode->value.asVar.pInit->ExprType == HB_ET_CODEBLOCK )
      {
         HB_BOOL fVParamsBlock =
            ( pNode->value.asVar.pInit->value.asCodeblock.flags
              & HB_BLOCK_VPARAMS ) != 0;
         if( fVParamsBlock )
         {
            /* `{|...| body}` — uniform dynamic[] shape,
               matches the cast emitted in HB_ET_CODEBLOCK. */
            fprintf( yyc, "Func<dynamic[], dynamic> %s = ",
                     pNode->value.asVar.szName );
         }
         else
         {
            /* the lambda's own signature (HB_ET_CODEBLOCK) */
            const char * aszHb[ HB_CS_MAXCBPARAMS ];
            char szFunc[ 512 ];
            hb_csBlockSig( pNode->value.asVar.pInit, NULL, 0, aszHb,
                           szFunc, sizeof( szFunc ) );
            fprintf( yyc, "%s %s = ", szFunc, pNode->value.asVar.szName );
         }
      }
      {
         /* Point empty-hash literals in the init at the
            declared key type (HASHN → decimal); coerce
            initializers of int-typed locals. */
         const char * szSavedKey = s_szHashKeyCs;
         HB_BOOL fBlock =
            pNode->value.asVar.pInit->ExprType == HB_ET_CODEBLOCK;
         HB_BOOL fIntCast = szType &&
            hb_stricmp( szType, "INTEGER" ) == 0 &&
            hb_csNeedsIntCast( pNode->value.asVar.pInit );
         const char * szDown =
            hb_csDowncastTo( szType, pNode->value.asVar.pInit );
         char   szCsType[ 512 ];
         char * szInit = NULL;
         hb_strncpy( szCsType, hb_csTypeMap( szType ), sizeof( szCsType ) - 1 );
         s_szHashKeyCs = hb_csHashKeyCsFor( szType );
         hb_csExpectLiteral( szType, pNode->value.asVar.pInit );
         /* `var` where the initialiser is one `new` of the
            declared type, which C# then infers */
         if( ! fBlock && ! fIntCast && ! szDown )
            szInit = hb_csCaptureExpr( pNode->value.asVar.pInit );
         if( szInit )
         {
            fprintf( yyc, "%s %s = %s",
                     hb_csInitIsNewOf( szInit, szCsType ) ? "var" : szCsType,
                     pNode->value.asVar.szName, szInit );
            hb_xfree( szInit );
         }
         else
         {
            if( ! fBlock )
               fprintf( yyc, "%s %s = ", szCsType,
                        pNode->value.asVar.szName );
            if( fIntCast )
               fprintf( yyc, "(long)(" );
            else if( szDown )
               fprintf( yyc, "(%s)", szDown );
            hb_csEmitExpr( pNode->value.asVar.pInit, yyc, HB_FALSE );
            if( fIntCast )
               fprintf( yyc, ")" );
         }
         s_szHashKeyCs = szSavedKey;
      }
      fprintf( yyc, ";\n" );
   }
   else
   {
      /* No initializer: NIL, the type's default written out
         (hb_csDefaultValue), unless C# sees it assigned before
         every read (hb_csDaNeedsDefault). Later FOREACH / catch
         statements whose loop variable shadows this local are
         handled in their own emit paths (HB_AST_FOREACH renames
         via __hb_fe_<name> and assigns to the outer). */
      const char * szCsType = hb_csTypeMap( szType );
      hb_csEmitIndent( yyc, iIndent );
      if( hb_csDaNeedsDefault( pNode->value.asVar.szName ) )
         fprintf( yyc, "%s %s = %s;\n", szCsType,
                  pNode->value.asVar.szName, hb_csDefaultValue( szCsType ) );
      else
         fprintf( yyc, "%s %s;\n", szCsType, pNode->value.asVar.szName );
   }
}

/* ---- Statement emitter ---- */

static void hb_csEmitNodeBody( PHB_AST_NODE pNode, FILE * yyc, int iIndent );

static void hb_csEmitNode( PHB_AST_NODE pNode, FILE * yyc, int iIndent )
{
   HB_BOOL fHidden = s_fHidden;

   if( ! pNode )
      return;

   s_fHidden = pNode->fHidden;
   hb_csEmitNodeBody( pNode, yyc, iIndent );
   s_fHidden = fHidden;
}

static void hb_csEmitNodeBody( PHB_AST_NODE pNode, FILE * yyc, int iIndent )
{
   /* A LOCAL declared where it is first used (hb_csScopeAnalyse): its type
      is known from here on, its declaration is written there */
   if( pNode->type == HB_AST_LOCAL && hb_csScMoved( pNode ) )
   {
      hb_csLocalTypeSet( pNode->value.asVar.szName, hb_csLocalDeclType( pNode ) );
      if( s_iLastLine > 0 && pNode->iLine > 0 )
         s_iLastLine = pNode->iLine;   /* its line, as a lifted default's */
      return;
   }

   /* A declared default (hb_csStmtDefaultKind). Lifted constant: nothing
      to emit — advance the line bookkeeping so the gap to the next
      statement is measured from here (0 at the top of a body means "no
      gap check" and stays). Boundary: the normalising local takes the
      guard's place, and from here on the parameter's references emit the
      local's name. The default expression is emitted before the alias
      goes active, so `?? <expr>` reads the raw parameter of any other
      slot it names. */
   {
      const char * szDefParam = NULL;
      const char * szDefType  = NULL;
      PHB_EXPR     pDefVal    = NULL;
      int iKind = hb_csStmtDefaultKind( pNode, &szDefParam, &pDefVal,
                                        &szDefType );
      if( iKind == 1 )
      {
         if( s_iLastLine > 0 && pNode->iLine > 0 )
            s_iLastLine = pNode->iLine;
         return;
      }
      if( iKind == 2 )
      {
         hb_csEmitBlankLines( yyc, pNode->iLine );
         if( pNode->iLine > 0 )
            s_iCurrentStmtLine = pNode->iLine;
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "%s %s = %s ?? ", hb_csTypeMap( szDefType ),
                  hb_csParamAliasName( szDefParam ), szDefParam );
         /* a whole-number parameter's default, as a write into an `i`
            local: `DEFAULT iMcNo TO aMCFlag[ F_MCNo ]`, an untyped value
            that holds a decimal, is no long without the cast */
         if( szDefType && hb_stricmp( szDefType, "INTEGER" ) == 0 &&
             hb_csNeedsIntCast( pDefVal ) )
         {
            fprintf( yyc, "(long)(" );
            hb_csEmitExpr( pDefVal, yyc, HB_FALSE );
            fprintf( yyc, ")" );
         }
         else
            hb_csEmitExpr( pDefVal, yyc, HB_FALSE );
         fprintf( yyc, ";\n" );
         hb_csParamAliasActivate( szDefParam );
         return;
      }
   }

   /* The routine-final RETURN left out (hb_csDroppedFinalReturn): one no
      path reaches, which Harbour insists on and C# would report as
      CS0162, and a void routine's last, which C# does not need. */
   if( pNode == s_pDroppedReturn )
   {
      if( s_iLastLine > 0 && pNode->iLine > 0 )
         s_iLastLine = pNode->iLine;
      return;
   }

   if( pNode->iLine > 0 )
      s_iCurrentStmtLine = pNode->iLine;

   /* Blank line preservation */
   switch( pNode->type )
   {
      case HB_AST_STATIC:
      case HB_AST_MEMVAR:
         /* Skipped nodes — don't update line tracking so they
            don't create spurious blank lines in the output */
         break;

      case HB_AST_EXPRSTMT:
      case HB_AST_LOCAL:
      case HB_AST_PUBLIC:
      case HB_AST_PRIVATE:
      case HB_AST_RETURN:
      case HB_AST_EXIT:
      case HB_AST_LOOP:
      case HB_AST_BREAK:
      case HB_AST_COMMENT:
      case HB_AST_CSHARP:
         hb_csEmitBlankLines( yyc, pNode->iLine );
         break;
      default:
         if( pNode->iLine > 0 && s_iLastLine > 0 && pNode->iLine > s_iLastLine + 1 )
            fprintf( yyc, "\n" );
         s_iLastLine = 0;
         break;
   }

   switch( pNode->type )
   {
      case HB_AST_EXPRSTMT:
      {
         PHB_EXPR pStmtExpr = pNode->value.asExprStmt.pExpr;
         /* `HB_SYMBOL_UNUSED(x)` expands via std.ch to `((x))` — purely
            an "I know this is unused, don't warn" pragma in Harbour.
            By emit time it's an expression statement whose expression
            is a bare variable / literal / message access / array index,
            none of which are valid statement forms in C# (CS0201:
            "Only assignment, call, increment, decrement, await, and
            new object expressions can be used as a statement"). Skip
            these — the Harbour intent is "no-op", and that's exactly
            what emitting nothing produces. A bare `obj:member` (SEND
            with no parms) falls in this bucket too; a SEND with parms
            is a real method call and stays. */
         if( pStmtExpr )
         {
            HB_BOOL fValueless = HB_FALSE;
            /* Peel one-element HB_ET_LIST wrappers — `((lNarrow))` from
               the HB_SYMBOL_UNUSED macro arrives as a LIST around the
               variable, not the variable directly. */
            PHB_EXPR pInner = pStmtExpr;
            while( pInner &&
                   ( pInner->ExprType == HB_ET_LIST ||
                     pInner->ExprType == HB_ET_ARGLIST ) &&
                   pInner->value.asList.pExprList &&
                   ! pInner->value.asList.pExprList->pNext )
               pInner = pInner->value.asList.pExprList;
            switch( pInner ? pInner->ExprType : 0 )
            {
               case HB_ET_VARIABLE: case HB_ET_VARREF:
               case HB_ET_NUMERIC:  case HB_ET_STRING:
               case HB_ET_LOGICAL:  case HB_ET_NIL:
               case HB_ET_DATE:     case HB_ET_TIMESTAMP:
               case HB_ET_ARRAYAT:
                  fValueless = HB_TRUE;
                  break;
               case HB_ET_SEND:
                  if( ! pInner->value.asMessage.pParms )
                  {
                     /* In Harbour a paren-less send statement still
                        dispatches the message (SENDSHORT 0 + POP) —
                        executing the METHOD if the name is one. C#
                        can't reproduce that without knowing the member
                        kind (obj.Member; is CS0201, obj.Member(); is
                        wrong for DATA), so the statement is dropped —
                        but audibly, since a side-effecting method call
                        may be vanishing. Harbour itself flags the
                        construct W0027, and -es2 builds reject it. */
                     char szDesc[ 160 ];
                     hb_snprintf( szDesc, sizeof( szDesc ),
                                  "parameterless send statement (:%s) — dispatch dropped",
                                  pInner->value.asMessage.szMessage ?
                                     pInner->value.asMessage.szMessage : "?" );
                     hb_csWarnUnsupported( szDesc );
                     fValueless = HB_TRUE;
                  }
                  break;
               case HB_ET_MACRO:
                  hb_csWarnUnsupported( "macro statement (&name)" );
                  fValueless = HB_TRUE;
                  break;
               case HB_ET_ALIASVAR:
                  /* The parser wraps every unresolved bare identifier
                     — file-scope STATICs, PUBLICs, case-typo'd locals
                     — as an implicit `MEMVAR->name` ALIASVAR. The
                     expression-position handler resolves that shape
                     silently (see the HB_ET_ALIASVAR emit), so as a
                     valueless statement it's just the VARIABLE case
                     in disguise: skip without warning. Only a
                     malformed alias shape earns the W0016. */
                  if( pInner->value.asAlias.pAlias &&
                      pInner->value.asAlias.pAlias->ExprType == HB_ET_ALIAS &&
                      pInner->value.asAlias.pVar &&
                      pInner->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
                  {
                     fValueless = HB_TRUE;
                     break;
                  }
                  hb_csWarnUnsupported( "ALIAS reference (alias->var)" );
                  fValueless = HB_TRUE;
                  break;
               case HB_ET_ALIASEXPR:
                  /* Workarea-alias statement (`Flags->( dbCloseArea() )`).
                     Emitting `HbRuntime.MacroStub;` here would surface
                     as CS0201 since MacroStub is a static field. Fire
                     the same W0016 the expression-form emit would have
                     raised, then skip the statement — the unsupported
                     expression isn't reachable at compile-time anyway. */
                  hb_csWarnUnsupported( "ALIAS expression (alias->( expr ))" );
                  fValueless = HB_TRUE;
                  break;
               default:
                  break;
            }
            if( fValueless )
            {
               s_iLastLine = pNode->iLine;
               break;
            }
         }
         /* iif(cond, a, b) used as a statement can't be emitted as a
            C# ternary — "(a ? b : c);" is rejected by CS0201. Expand
            it to an if/else so both branches can be call statements
            (the common Harbour idiom: `iif(cond, DoThing(), )`). */
         if( pStmtExpr && pStmtExpr->ExprType == HB_ET_IIF &&
             pStmtExpr->value.asList.pExprList )
         {
            PHB_EXPR pCond = pStmtExpr->value.asList.pExprList;
            PHB_EXPR pTrue = pCond->pNext;
            PHB_EXPR pFalse = pTrue ? pTrue->pNext : NULL;
            HB_BOOL fWrap = hb_csConditionNeedsBoolUnwrap( pCond );

            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "if (" );
            hb_csEmitExpr( pCond, yyc, HB_FALSE );
            if( fWrap )
               fprintf( yyc, " == true" );
            fprintf( yyc, ")\n" );
            hb_csEmitIndent( yyc, iIndent + 1 );
            if( pTrue && pTrue->ExprType != HB_ET_NONE )
            {
               hb_csEmitExpr( pTrue, yyc, HB_FALSE );
               fprintf( yyc, ";\n" );
            }
            else
               fprintf( yyc, ";\n" );
            if( pFalse && pFalse->ExprType != HB_ET_NONE )
            {
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "else\n" );
               hb_csEmitIndent( yyc, iIndent + 1 );
               hb_csEmitExpr( pFalse, yyc, HB_FALSE );
               fprintf( yyc, ";\n" );
            }
            break;
         }
         /* ref-shim: a call statement passing a typed lvalue by-ref to
            a `ref dynamic` (USUAL) parameter. C# ref invariance rejects
            it directly, so wrap the call in a brace block that copies
            each such lvalue through a `dynamic` temp and back. Covers a
            bare call `Foo(@x)` and a plain `var := Foo(@x)`; richer LHS
            / expression-context calls fall through to the plain emit. */
         {
            PHB_EXPR pCall     = NULL;
            PHB_EXPR pAsgnLeft = NULL;
            if( pStmtExpr && ( pStmtExpr->ExprType == HB_ET_FUNCALL ||
                               pStmtExpr->ExprType == HB_ET_SEND ) )
               pCall = pStmtExpr;
            else if( pStmtExpr && pStmtExpr->ExprType == HB_EO_ASSIGN &&
                     pStmtExpr->value.asOperator.pLeft &&
                     ( pStmtExpr->value.asOperator.pLeft->ExprType == HB_ET_VARIABLE ||
                       pStmtExpr->value.asOperator.pLeft->ExprType == HB_ET_SEND ||
                       pStmtExpr->value.asOperator.pLeft->ExprType == HB_ET_ARRAYAT ) &&
                     pStmtExpr->value.asOperator.pRight &&
                     ( pStmtExpr->value.asOperator.pRight->ExprType == HB_ET_FUNCALL ||
                       pStmtExpr->value.asOperator.pRight->ExprType == HB_ET_SEND ) )
            {
               pCall     = pStmtExpr->value.asOperator.pRight;
               pAsgnLeft = pStmtExpr->value.asOperator.pLeft;
            }
            if( pCall )
            {
               HB_BOOL aShim[ HB_CS_MAXSHIM ];
               int iShims = hb_csCollectRefShims( pCall, aShim, HB_CS_MAXSHIM );
               if( iShims > 0 )
               {
                  const char * szFunc = NULL;
                  PHB_EXPR pHead = NULL;
                  char szKey[ 256 ];
                  int iBase = s_iShimDepth++;

                  hb_csCallView( pCall, &szFunc, &pHead, szKey, sizeof( szKey ) );

                  hb_csEmitIndent( yyc, iIndent );
                  fprintf( yyc, "{\n" );
                  /* temps of each parameter's type, seeded from the lvalues */
                  hb_csEmitShimTemps( szFunc, pHead, aShim, iBase, yyc,
                                      iIndent + 1 );
                  /* the call — hb_csEmitCallArgs swaps in `ref _hbref<base>_N` */
                  hb_csEmitIndent( yyc, iIndent + 1 );
                  {
                     /* the same (long) coercion a plain `n := call` gets
                        when n is integral and the call is not */
                     HB_BOOL fIntCast = pAsgnLeft &&
                        ( ( pAsgnLeft->ExprType == HB_ET_VARIABLE &&
                            hb_csVarIsInteger( pAsgnLeft->value.asSymbol.name ) ) ||
                          hb_csSendMemberIsInteger( pAsgnLeft ) ) &&
                        hb_csNeedsIntCast( pCall );
                     if( pAsgnLeft )
                     {
                        hb_csEmitExpr( pAsgnLeft, yyc, HB_FALSE );
                        fprintf( yyc, fIntCast ? " = (long)(" : " = " );
                     }
                     s_aRefShim = aShim;
                     s_iRefShimBase = iBase;
                     hb_csEmitExpr( pCall, yyc, HB_FALSE );
                     fprintf( yyc, fIntCast ? ");\n" : ";\n" );
                  }
                  hb_csEmitShimWriteback( pHead, aShim, iBase, yyc, iIndent + 1 );
                  hb_csEmitIndent( yyc, iIndent );
                  fprintf( yyc, "}\n" );
                  hb_csEndShimBlock();
                  break;
               }
            }
         }
         hb_csEmitIndent( yyc, iIndent );
         hb_csEmitExpr( pStmtExpr, yyc, HB_FALSE );
         fprintf( yyc, ";\n" );
         break;
      }

      case HB_AST_RETURN:
         if( pNode->value.asReturn.pExpr && ! s_fVoidFunc )
         {
            /* Hoist a ref-passing call out of the return expression (C#
               ref invariance can't be shimmed mid-expression). */
            PHB_EXPR pHoist =
               hb_csFindShimCall( pNode->value.asReturn.pExpr, 0 );
            int iRetInd = iIndent;
            if( pHoist )
            {
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "{\n" );
               hb_csBeginHoist( pHoist, yyc, iIndent + 1 );
               iRetInd = iIndent + 1;
            }
            hb_csEmitIndent( yyc, iRetInd );
            fprintf( yyc, "return " );
            {
               /* a function declared (or typed) a subclass returning its parent */
               const char * szDown =
                  hb_csDowncastTo( s_szRetHbType, pNode->value.asReturn.pExpr );
               /* a return declared INTEGER takes a decimal expression as a
                  write into an `i` local does, cast: `RETURN Len( ::aBuffer )`,
                  `RETURN nID` of a `%` result (GetSaleIndex, GetBuffID) */
               HB_BOOL fIntCast = s_szRetHbType &&
                  hb_stricmp( s_szRetHbType, "INTEGER" ) == 0 &&
                  hb_csNeedsIntCast( pNode->value.asReturn.pExpr );
               /* a function that returns its T: anything but a T of its
                  own (its default, a T local) is converted, a whole
                  decimal for a whole T and nothing with a fraction */
               HB_BOOL fAsParam = hb_astIsTypeParam( s_szRetHbType ) &&
                  ! hb_csCsTypeIs( hb_csExprCsType( pNode->value.asReturn.pExpr ),
                                   s_szRetHbType );
               if( fAsParam )
                  fprintf( yyc, "%s<%s>(", hb_csRuntime( "HbAs" ), s_szRetHbType );
               else if( fIntCast )
                  fprintf( yyc, "(long)(" );
               else if( szDown )
                  fprintf( yyc, "(%s)", szDown );
               hb_csExpectLiteral( s_szRetHbType, pNode->value.asReturn.pExpr );
               hb_csEmitExpr( pNode->value.asReturn.pExpr, yyc, HB_FALSE );
               if( fAsParam || fIntCast )
                  fprintf( yyc, ")" );
            }
            fprintf( yyc, ";\n" );
            s_pHoistCall = NULL;
            if( pHoist )
            {
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "}\n" );
               hb_csEndShimBlock();
            }
         }
         else
         {
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "return;\n" );
         }
         break;

      case HB_AST_QOUT:
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "%s(", hb_csRuntime( "QOut" ) );
         if( pNode->value.asQOut.pExprList )
            hb_csEmitExpr( pNode->value.asQOut.pExprList, yyc, HB_FALSE );
         fprintf( yyc, ");\n" );
         break;

      case HB_AST_QQOUT:
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "%s(", hb_csRuntime( "QQOut" ) );
         if( pNode->value.asQOut.pExprList )
            hb_csEmitExpr( pNode->value.asQOut.pExprList, yyc, HB_FALSE );
         fprintf( yyc, ");\n" );
         break;

      case HB_AST_LOCAL:
         hb_csEmitLocalDecl( pNode, yyc, iIndent );
         break;

      case HB_AST_STATIC:
         /* STATIC is emitted as a static class field — skip in method body. */
         break;

      case HB_AST_MEMVAR:
         /* MEMVAR is a declaration hint — no C# equivalent needed. */
         break;

      case HB_AST_PUBLIC:
      case HB_AST_PRIVATE:
         {
            const char * szName = pNode->value.asVar.szName;

            /* PUBLIC name[size] — the field is declared in the owning
               .prg's Program-partial, so here we only emit the runtime
               array allocation. A same-name MEMVAR in this file is
               fine: its mangled field is skipped (see the Program-
               partial emit) and all references bind to the bare PUBLIC
               field. */
            if( pNode->type == HB_AST_PUBLIC &&
                pNode->value.asVar.fArrayDim &&
                pNode->value.asVar.pInit &&
                ( pNode->value.asVar.pInit->ExprType == HB_ET_ARGLIST ||
                  pNode->value.asVar.pInit->ExprType == HB_ET_LIST ) &&
                s_pRefTab && hb_refTabIsPublic( s_pRefTab, szName ) )
            {
               PHB_EXPR pDim = pNode->value.asVar.pInit->value.asList.pExprList;
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "%s = ", szName );
               hb_csEmitArrayNew( pDim, yyc );
               fprintf( yyc, ";\n" );
               break;
            }

            /* Plain `PUBLIC name` or `PUBLIC name := expr` on a PUBLIC
               that we registered in the reftab: emit as assignment to
               the shared Program-scope field (no local decl). */
            if( pNode->type == HB_AST_PUBLIC &&
                s_pRefTab && hb_refTabIsPublic( s_pRefTab, szName ) )
            {
               if( pNode->value.asVar.pInit )
               {
                  hb_csEmitIndent( yyc, iIndent );
                  fprintf( yyc, "%s = ", szName );
                  hb_csEmitExpr( pNode->value.asVar.pInit, yyc, HB_FALSE );
                  fprintf( yyc, ";\n" );
               }
               /* No init — the field is already `dynamic = default`. */
               break;
            }

            hb_csEmitIndent( yyc, iIndent );

            if( hb_csIsFileMemvar( szName ) )
            {
               /* PUBLIC/PRIVATE against a file-scope MEMVAR: assign to
                  the class-scope field rather than introducing a local. */
               fprintf( yyc, "%s_%s", s_szFileBase, szName );
               if( pNode->value.asVar.fArrayDim &&
                   pNode->value.asVar.pInit &&
                   ( pNode->value.asVar.pInit->ExprType == HB_ET_ARGLIST ||
                     pNode->value.asVar.pInit->ExprType == HB_ET_LIST ) )
               {
                  /* `name[size]` array-dim declaration: every
                     dimension, by HbRuntime.Array(). */
                  PHB_EXPR pDim =
                     pNode->value.asVar.pInit->value.asList.pExprList;
                  fprintf( yyc, " = " );
                  hb_csEmitArrayNew( pDim, yyc );
               }
               else if( pNode->value.asVar.pInit )
               {
                  fprintf( yyc, " = " );
                  hb_csEmitExpr( pNode->value.asVar.pInit, yyc, HB_FALSE );
               }
               else
                  fprintf( yyc, " = default" );
               fprintf( yyc, ";\n" );
            }
            else
            {
               const char * szType = pNode->value.asVar.szAlias ?
                  pNode->value.asVar.szAlias :
                  hb_astInferType( szName, pNode->value.asVar.pInit );

               /* PUBLIC/PRIVATE with no matching MEMVAR → treat as
                  local for now. Harbour's memvar storage is global, but
                  we don't model that in C# without the explicit MEMVAR
                  hoist. Test16 exercises this path. */
               fprintf( yyc, "%s %s", hb_csTypeMap( szType ), szName );
               if( pNode->value.asVar.pInit )
               {
                  fprintf( yyc, " = " );
                  hb_csEmitExpr( pNode->value.asVar.pInit, yyc, HB_FALSE );
               }
               fprintf( yyc, ";\n" );
            }
         }
         break;

      case HB_AST_IF:
      {
         /* A ref-passing call in the main condition can't be shimmed in
            place (C# ref invariance), so hoist it: open a brace, compute
            the call into a temp, then run the whole if on that temp. Only
            the main condition is hoisted — ELSEIF conditions run
            conditionally and mustn't be pulled out. */
         PHB_EXPR pHoist =
            hb_csFindShimCall( pNode->value.asIf.pCondition, 0 );
         int iIfInd = iIndent;
         if( pHoist )
         {
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "{\n" );
            hb_csBeginHoist( pHoist, yyc, iIndent + 1 );
            iIfInd = iIndent + 1;
         }
         hb_csEmitIndent( yyc, iIfInd );
         fprintf( yyc, "if (" );
         {
            HB_BOOL fWrap = hb_csConditionNeedsBoolUnwrap(
               pNode->value.asIf.pCondition );
            hb_csEmitExpr( pNode->value.asIf.pCondition, yyc, HB_FALSE );
            if( fWrap )
               fprintf( yyc, " == true" );
         }
         s_pHoistCall = NULL;   /* stop substituting before the bodies */
         fprintf( yyc, ")\n" );
         hb_csEmitIndent( yyc, iIfInd );
         fprintf( yyc, "{\n" );
         if( pNode->value.asIf.pThen )
            hb_csEmitBlock( pNode->value.asIf.pThen, yyc, iIfInd + 1 );
         hb_csEmitIndent( yyc, iIfInd );
         fprintf( yyc, "}\n" );

         /* ELSEIF chain */
         {
            PHB_AST_NODE pElseIf = pNode->value.asIf.pElseIfs;
            while( pElseIf )
            {
               HB_BOOL fWrap = hb_csConditionNeedsBoolUnwrap(
                  pElseIf->value.asElseIf.pCondition );
               hb_csEmitIndent( yyc, iIfInd );
               fprintf( yyc, "else if (" );
               hb_csEmitExpr( pElseIf->value.asElseIf.pCondition, yyc, HB_FALSE );
               if( fWrap )
                  fprintf( yyc, " == true" );
               fprintf( yyc, ")\n" );
               hb_csEmitIndent( yyc, iIfInd );
               fprintf( yyc, "{\n" );
               s_iLastLine = 0;
               if( pElseIf->value.asElseIf.pBody )
                  hb_csEmitBlock( pElseIf->value.asElseIf.pBody, yyc, iIfInd + 1 );
               hb_csEmitIndent( yyc, iIfInd );
               fprintf( yyc, "}\n" );
               pElseIf = pElseIf->pNext;
            }
         }

         if( pNode->value.asIf.pElse )
         {
            hb_csEmitIndent( yyc, iIfInd );
            fprintf( yyc, "else\n" );
            hb_csEmitIndent( yyc, iIfInd );
            fprintf( yyc, "{\n" );
            s_iLastLine = 0;
            hb_csEmitBlock( pNode->value.asIf.pElse, yyc, iIfInd + 1 );
            hb_csEmitIndent( yyc, iIfInd );
            fprintf( yyc, "}\n" );
         }
         if( pHoist )
         {
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "}\n" );
            hb_csEndShimBlock();
         }
         break;
      }

      case HB_AST_DOWHILE:
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "while (" );
         hb_csEmitExpr( pNode->value.asWhile.pCondition, yyc, HB_FALSE );
         fprintf( yyc, ")\n" );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "{\n" );
         if( pNode->value.asWhile.pBody )
            hb_csEmitBlock( pNode->value.asWhile.pBody, yyc, iIndent + 1 );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "}\n" );
         break;

      case HB_AST_FOR:
         {
            /* The loop's direction is its step's sign, decided as
               Harbour's code generator decides it: a constant step
               (hb_compExprAsNumSign 1 / -1, none at all is +1) counts
               up with `<=` or down with `>=`; any other step (0: a
               variable, an expression, a literal 0) is tested at run
               time on every pass, as HB_P_FORTEST does — `STEP nDir`
               with a negative nDir once looped forever on `<=`. */
            int iSign = pNode->value.asFor.pStep ?
                        hb_compExprAsNumSign( pNode->value.asFor.pStep ) : 1;
            HB_CS_SCVAR * pDecl = hb_csScDeclaredBy( pNode, pNode->value.asFor.szVar,
                                                     HB_CS_SC_FOR );
            hb_csEmitIndent( yyc, iIndent );

            if( pDecl )
               fprintf( yyc, "for (%s %s = ",
                        hb_csTypeMap( hb_csLocalDeclType( pDecl->pLocal ) ),
                        pNode->value.asFor.szVar );
            else
               fprintf( yyc, "for (%s = ", pNode->value.asFor.szVar );
            if( hb_csVarIsInteger( pNode->value.asFor.szVar ) &&
                hb_csNeedsIntCast( pNode->value.asFor.pStart ) )
            {
               fprintf( yyc, "(long)(" );
               hb_csEmitExpr( pNode->value.asFor.pStart, yyc, HB_FALSE );
               fprintf( yyc, ")" );
            }
            else
               hb_csEmitExpr( pNode->value.asFor.pStart, yyc, HB_FALSE );
            if( iSign != 0 )
            {
               fprintf( yyc, "; %s %s ", pNode->value.asFor.szVar,
                        iSign < 0 ? ">=" : "<=" );
               /* fParen: `TO ( nLen := Len( a ) )` keeps its parentheses —
                  C# `=` binds looser than `<=` (CS0131) */
               hb_csEmitExpr( pNode->value.asFor.pEnd, yyc, HB_TRUE );
            }
            else
            {
               /* the end, then the step: Harbour's order of evaluation */
               fprintf( yyc, "; %s(%s, ", hb_csRuntime( "ForTest" ), pNode->value.asFor.szVar );
               hb_csEmitExpr( pNode->value.asFor.pEnd, yyc, HB_FALSE );
               fprintf( yyc, ", " );
               hb_csEmitExpr( pNode->value.asFor.pStep, yyc, HB_FALSE );
               fprintf( yyc, ")" );
            }
            fprintf( yyc, "; %s", pNode->value.asFor.szVar );
            if( pNode->value.asFor.pStep )
            {
               fprintf( yyc, " += " );
               hb_csEmitExpr( pNode->value.asFor.pStep, yyc, HB_FALSE );
            }
            else
               fprintf( yyc, "++" );
            fprintf( yyc, ")\n" );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "{\n" );
            if( pNode->value.asFor.pBody )
               hb_csEmitBlock( pNode->value.asFor.pBody, yyc, iIndent + 1 );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "}\n" );
         }
         break;

      case HB_AST_FOREACH:
         {
            /* If the loop variable name matches a method-level local,
               emit with a renamed inner iterator and assign-to-outer to
               avoid CS0136 (shadowing a local in a parent scope). */
            PHB_EXPR pFEVar = pNode->value.asForEach.pVar;
            const char * szFEName = NULL;
            if( pFEVar )
            {
               PHB_EXPR pUnwrap = pFEVar;
               if( ( pUnwrap->ExprType == HB_ET_ARGLIST ||
                     pUnwrap->ExprType == HB_ET_LIST ) &&
                   pUnwrap->value.asList.pExprList )
                  pUnwrap = pUnwrap->value.asList.pExprList;
               if( pUnwrap->ExprType == HB_ET_VARIABLE ||
                   pUnwrap->ExprType == HB_ET_VARREF )
                  szFEName = pUnwrap->value.asSymbol.name;
            }
            if( szFEName && s_iEnumPairDepth < HB_CS_MAX_ENUMPAIR &&
                hb_csBlockUsesEnumMsg( pNode->value.asForEach.pBody, szFEName ) )
            {
               /* Harbour binds the variable to the VALUE and hands the
                  key out through `x:__enumKey()`; C# iterating a
                  Dictionary yields pairs. So the loop runs over
                  HbRuntime.HbEnumPairs — (key, value) for a hash,
                  (1-based index, element) for an array — the variable
                  is the pair's Value and the messages read the pair. */
               HB_BOOL fLocal = hb_csIsMethodLocal( szFEName );
               HB_CS_SCVAR * pDecl = hb_csScDeclaredBy( pNode, szFEName,
                                                        HB_CS_SC_FOREACH );
               char szDeclCs[ 512 ];
               szDeclCs[ 0 ] = '\0';
               if( pDecl )
                  hb_snprintf( szDeclCs, sizeof( szDeclCs ), "%s ",
                               hb_csTypeMap( hb_csLocalDeclType( pDecl->pLocal ) ) );
               s_aEnumPairVar[ s_iEnumPairDepth++ ] = szFEName;
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "foreach (var __hb_kv_%s in %s(", szFEName, hb_csRuntime( "HbEnumPairs" ) );
               hb_csEmitExpr( pNode->value.asForEach.pEnum, yyc, HB_FALSE );
               fprintf( yyc, "%s))\n", pNode->value.asForEach.iDir < 0 ? ", true" : "" );
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "{\n" );
               hb_csEmitIndent( yyc, iIndent + 1 );
               fprintf( yyc, "%s%s = __hb_kv_%s.Value;\n",
                        fLocal ? szDeclCs : "dynamic ", szFEName, szFEName );
               if( pNode->value.asForEach.pBody )
                  hb_csEmitBlock( pNode->value.asForEach.pBody, yyc, iIndent + 1 );
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "}\n" );
               s_iEnumPairDepth--;
               break;
            }
            if( szFEName && hb_csIsMethodLocal( szFEName ) )
            {
               /* The temporary takes the local's type (`foreach (string
                  __hb_fe_cLine in …)`), which is how a C# author writes
                  the loop (plan C9, 2026-09-29). A typed foreach converts
                  each element with an explicit cast, so an integer loop
                  variable acts as an integer (Alex): a decimal element is
                  cast `(long)`, as a decimal written into an `i` name is
                  anywhere else. The `dynamic` temporary's implicit
                  assignment threw on any decimal, a whole one too. */
               /* Declared by the loop (hb_csScopeAnalyse): the foreach's
                  own variable when the body never assigns it and it is
                  of the local's type, else the local declared from the
                  element at the top of the body. */
               const char * szFETmp = hb_csTypeMap( hb_csArgVarType( szFEName ) );
               HB_CS_SCVAR * pDecl = hb_csScDeclaredBy( pNode, szFEName,
                                                        HB_CS_SC_FOREACH );
               char szFECs[ 512 ];
               char szDeclCs[ 512 ];
               HB_BOOL fOwn;
               hb_strncpy( szFECs, szFETmp ? szFETmp : "dynamic", sizeof( szFECs ) - 1 );
               szDeclCs[ 0 ] = '\0';
               if( pDecl )
                  hb_strncpy( szDeclCs, hb_csTypeMap( hb_csLocalDeclType( pDecl->pLocal ) ),
                              sizeof( szDeclCs ) - 1 );
               fOwn = pDecl && strcmp( szDeclCs, szFECs ) == 0 &&
                      ! hb_csScFindBlock( pNode->value.asForEach.pBody, szFEName,
                                          HB_CS_SC_WRITES );
               hb_csEmitIndent( yyc, iIndent );
               if( fOwn )
                  fprintf( yyc, "foreach (%s %s in ", szFECs, szFEName );
               else
                  fprintf( yyc, "foreach (%s __hb_fe_%s in ", szFECs, szFEName );
               hb_csEmitForEachSource( pNode->value.asForEach.pEnum,
                                       pNode->value.asForEach.iDir, yyc );
               fprintf( yyc, ")\n" );
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "{\n" );
               if( ! fOwn )
               {
                  hb_csEmitIndent( yyc, iIndent + 1 );
                  fprintf( yyc, "%s%s%s = __hb_fe_%s;\n", szDeclCs, pDecl ? " " : "",
                           szFEName, szFEName );
               }
               if( pNode->value.asForEach.pBody )
                  hb_csEmitBlock( pNode->value.asForEach.pBody, yyc, iIndent + 1 );
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "}\n" );
               break;
            }
         }
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "foreach (dynamic " );
         hb_csEmitExpr( pNode->value.asForEach.pVar, yyc, HB_FALSE );
         fprintf( yyc, " in " );
         hb_csEmitForEachSource( pNode->value.asForEach.pEnum,
                                 pNode->value.asForEach.iDir, yyc );
         fprintf( yyc, ")\n" );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "{\n" );
         if( pNode->value.asForEach.pBody )
            hb_csEmitBlock( pNode->value.asForEach.pBody, yyc, iIndent + 1 );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "}\n" );
         break;

      case HB_AST_EXIT:
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "break;\n" );
         break;

      case HB_AST_LOOP:
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "continue;\n" );
         break;

      case HB_AST_BREAK:
         /* BREAK [<value>]: to the nearest BEGIN SEQUENCE, whose
            RECOVER USING gets the value (NIL without one) */
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "throw new HbBreak(" );
         if( pNode->value.asBreak.pExpr )
            hb_csEmitExpr( pNode->value.asBreak.pExpr, yyc, HB_FALSE );
         fprintf( yyc, ");\n" );
         break;

      case HB_AST_DOCASE:
         /* DO CASE → if/else if chain */
         {
            PHB_AST_NODE pCase = pNode->value.asDoCase.pCases;
            HB_BOOL fFirst = HB_TRUE;
            while( pCase )
            {
               hb_csEmitIndent( yyc, iIndent );
               if( fFirst )
               {
                  fprintf( yyc, "if (" );
                  fFirst = HB_FALSE;
               }
               else
                  fprintf( yyc, "else if (" );
               hb_csEmitExpr( pCase->value.asCase.pCondition, yyc, HB_FALSE );
               fprintf( yyc, ")\n" );
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "{\n" );
               s_iLastLine = 0;
               if( pCase->value.asCase.pBody )
                  hb_csEmitBlock( pCase->value.asCase.pBody, yyc, iIndent + 1 );
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "}\n" );
               pCase = pCase->pNext;
            }
         }
         if( pNode->value.asDoCase.pOtherwise )
         {
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "else\n" );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "{\n" );
            s_iLastLine = 0;
            hb_csEmitBlock( pNode->value.asDoCase.pOtherwise, yyc, iIndent + 1 );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "}\n" );
         }
         break;

      case HB_AST_SWITCH:
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "switch (" );
         hb_csEmitExpr( pNode->value.asSwitch.pSwitch, yyc, HB_FALSE );
         fprintf( yyc, ")\n" );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "{\n" );
         {
            /* Harbour runs from the matching CASE on, through the CASEs
               after it, until an EXIT: `CASE "C"; CASE "M"; x := ""; EXIT`
               is one body for both. C# falls through only between labels
               with no statement between them, so a CASE with no
               statements stacks its label on the next (on `default:` when
               it is the last), and a body that can run on says where to,
               `goto case <next>;` or `goto default;`. A `break;` there
               had ended every CASE: sqlthelpers.prg's
               GetDefaultFromType() gave NIL for "C", "M", "N" and every
               label but the last of each group. */
            PHB_AST_NODE pCase = pNode->value.asSwitch.pCases;
            while( pCase && ! pCase->value.asCase.pCondition )
               pCase = pCase->pNext;
            while( pCase )
            {
               PHB_AST_NODE pNext = pCase->pNext;
               while( pNext && ! pNext->value.asCase.pCondition )
                  pNext = pNext->pNext;
               hb_csEmitIndent( yyc, iIndent + 1 );
               fprintf( yyc, "case " );
               hb_csEmitExpr( pCase->value.asCase.pCondition, yyc, HB_FALSE );
               fprintf( yyc, ":\n" );
               s_iLastLine = 0;
               if( pCase->value.asCase.pBody )
                  hb_csEmitBlock( pCase->value.asCase.pBody, yyc, iIndent + 2 );
               if( ! hb_csBlockLastStmt( pCase->value.asCase.pBody ) )
               {
                  /* no statements: the label stacks on the next one */
                  if( ! pNext && ! pNode->value.asSwitch.pDefault )
                  {
                     hb_csEmitIndent( yyc, iIndent + 2 );
                     fprintf( yyc, "break;\n" );
                  }
               }
               else if( ! hb_csBlockEndsWithBreak( pCase->value.asCase.pBody ) )
               {
                  hb_csEmitIndent( yyc, iIndent + 2 );
                  if( pNext )
                  {
                     fprintf( yyc, "goto case " );
                     hb_csEmitExpr( pNext->value.asCase.pCondition, yyc, HB_FALSE );
                     fprintf( yyc, ";\n" );
                  }
                  else if( pNode->value.asSwitch.pDefault )
                     fprintf( yyc, "goto default;\n" );
                  else
                     fprintf( yyc, "break;\n" );
               }
               pCase = pNext;
            }
         }
         if( pNode->value.asSwitch.pDefault )
         {
            hb_csEmitIndent( yyc, iIndent + 1 );
            fprintf( yyc, "default:\n" );
            s_iLastLine = 0;
            hb_csEmitBlock( pNode->value.asSwitch.pDefault, yyc, iIndent + 2 );
            if( ! hb_csBlockEndsWithBreak( pNode->value.asSwitch.pDefault ) )
            {
               hb_csEmitIndent( yyc, iIndent + 2 );
               fprintf( yyc, "break;\n" );
            }
         }
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "}\n" );
         break;

      case HB_AST_BEGINSEQ:
      {
         /* BEGIN SEQUENCE → try / catch / finally (Alex, 2026-09-22).
            BREAK throws HbBreak carrying its value. A plain sequence
            catches only that: a runtime error in its body goes on to the
            error block at the entry point, as it does in Harbour, where
            POS X's DefError logs and quits. WITH { |e| break(e) }, the
            one error block accepted (E0101), sends every runtime error
            to RECOVER, so that sequence catches every exception but a
            QUIT (HbQuit, which no sequence takes) and RECOVER USING gets
            the Error object HbError.From makes of it
            (NIL with { || break() }; an explicit BREAK's own value either
            way). Without RECOVER, Harbour ends a BREAK at END — or, with
            ALWAYS, runs ALWAYS and lets it go on outward (HB_P_ALWAYSEND
            restores the request), which a finally with no catch does. */
         const char * szRecVar = pNode->value.asSeq.szRecoverVar;
         HB_BOOL fWith   = pNode->value.asSeq.fWith;
         HB_BOOL fAlways = pNode->value.asSeq.pAlways != NULL;
         HB_BOOL fCatch  = pNode->value.asSeq.pRecover != NULL || ! fAlways;
         char szCatchVar[ 24 ];

         s_iSeqDepth++;
         hb_snprintf( szCatchVar, sizeof( szCatchVar ), "__hb_%s%d",
                      fWith ? "ex" : "brk", s_iSeqDepth );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "try\n" );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "{\n" );
         s_iLastLine = 0;
         if( pNode->value.asSeq.pBody )
            hb_csEmitBlock( pNode->value.asSeq.pBody, yyc, iIndent + 1 );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "}\n" );
         if( fCatch )
         {
            HB_BOOL fValue = szRecVar && pNode->value.asSeq.pRecover;

            if( fWith && ! pNode->value.asSeq.pRecover && s_pCompCtx )
               hb_compGenWarning( s_pCompCtx, hb_comp_szWarnings, 'W',
                                  HB_COMP_WARN_MEANINGLESS,
                                  "BEGIN SEQUENCE WITH and no RECOVER/ALWAYS — errors silently swallowed",
                                  NULL );
            hb_csEmitIndent( yyc, iIndent );
            if( fWith )
               /* every exception but a QUIT (family 10), which no
                  sequence takes */
               fprintf( yyc, "catch (Exception %s) when (%s is not HbQuit)\n",
                        szCatchVar, szCatchVar );
            else if( fValue )
               fprintf( yyc, "catch (HbBreak %s)\n", szCatchVar );
            else
               fprintf( yyc, "catch (HbBreak)\n" );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "{\n" );
            s_iLastLine = 0;
            if( fValue )
            {
               hb_csEmitIndent( yyc, iIndent + 1 );
               if( ! fWith )
                  fprintf( yyc, "%s = %s.Value;\n", szRecVar, szCatchVar );
               else if( pNode->value.asSeq.szWithParam )
                  fprintf( yyc, "%s = HbError.From(%s);\n", szRecVar, szCatchVar );
               else
                  fprintf( yyc, "%s = HbBreak.ValueOf(%s);\n", szRecVar, szCatchVar );
            }
            if( pNode->value.asSeq.pRecover )
               hb_csEmitBlock( pNode->value.asSeq.pRecover, yyc, iIndent + 1 );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "}\n" );
         }
         else if( fWith )
         {
            /* WITH and ALWAYS, no RECOVER: the runtime error, made a
               BREAK by the block, runs ALWAYS and goes on outward as a
               BREAK — which is what an outer plain sequence catches */
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "catch (Exception %s) when (%s is not (HbBreak or HbQuit))\n",
                     szCatchVar, szCatchVar );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "{\n" );
            hb_csEmitIndent( yyc, iIndent + 1 );
            if( pNode->value.asSeq.szWithParam )
               fprintf( yyc, "throw new HbBreak(HbError.From(%s));\n", szCatchVar );
            else
               fprintf( yyc, "throw new HbBreak();\n" );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "}\n" );
         }
         if( pNode->value.asSeq.pAlways )
         {
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "finally\n" );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "{\n" );
            s_iLastLine = 0;
            hb_csEmitBlock( pNode->value.asSeq.pAlways, yyc, iIndent + 1 );
            hb_csEmitIndent( yyc, iIndent );
            fprintf( yyc, "}\n" );
         }
         s_iSeqDepth--;
         break;
      }

      case HB_AST_WITHOBJECT:
         {
            /* WITH OBJECT — emit body with implicit object reference */
            PHB_EXPR pSavedWith = s_pWithObject;
            s_pWithObject = pNode->value.asWithObj.pObject;
            s_iLastLine = 0;
            if( pNode->value.asWithObj.pBody )
               hb_csEmitBlock( pNode->value.asWithObj.pBody, yyc, iIndent );
            s_pWithObject = pSavedWith;
         }
         break;

      case HB_AST_CSHARP:
         /* A block inside a routine (fStatement, hb_pp_PragmaCSharp) is
            C# statements: written here, re-indented to the body. A
            file-scope block is flushed at namespace level by
            hb_csEmitCSharpBlocks and never emitted in a body. */
         if( pNode->value.asCSharp.fStatement && pNode->value.asCSharp.szText )
         {
            const char * p = pNode->value.asCSharp.szText;
            HB_SIZE nMin = ( HB_SIZE ) -1;

            /* the block's own common indentation, over its non-blank lines */
            while( *p )
            {
               HB_SIZE n = 0;
               while( p[ n ] == ' ' || p[ n ] == '\t' )
                  n++;
               if( p[ n ] && p[ n ] != '\n' && p[ n ] != '\r' && n < nMin )
                  nMin = n;
               while( *p && *p != '\n' )
                  p++;
               if( *p )
                  p++;
            }
            if( nMin == ( HB_SIZE ) -1 )
               nMin = 0;
            for( p = pNode->value.asCSharp.szText; *p; )
            {
               const char * pEol = p;
               HB_SIZE nLen;
               while( *pEol && *pEol != '\n' )
                  pEol++;
               nLen = ( HB_SIZE ) ( pEol - p );
               if( nLen && p[ nLen - 1 ] == '\r' )
                  nLen--;
               if( nLen > nMin )
               {
                  hb_csEmitIndent( yyc, iIndent );
                  fwrite( p + nMin, 1, nLen - nMin, yyc );
               }
               fputc( '\n', yyc );
               p = *pEol ? pEol + 1 : pEol;
            }
         }
         break;

      case HB_AST_COMMENT:
         {
            const char * szText = pNode->value.asComment.szText;
            /* The by-ref convention marker (a block comment
               containing just `@`) tags a parameter for the reftab
               scanner at parse time. By the C# emit pass the reftab
               has already consumed the signal and the canonical
               signature carries `ref` on the right slots, so the
               comment has no residual purpose. Drop it rather than
               forwarding an orphan marker into the emitted method
               body where it's just noise. szText arrives with the
               block-comment delimiters intact; char-by-char test
               below so we don't embed them literally in the
               enclosing block comment. */
            if( szText[ 0 ] == '/' && szText[ 1 ] == '*' &&
                szText[ 2 ] == '@' && szText[ 3 ] == '*' &&
                szText[ 4 ] == '/' && szText[ 5 ] == '\0' )
               break;
            hb_csEmitIndent( yyc, iIndent );
            /* Convert Harbour-specific comment styles to C# // */
            if( szText[ 0 ] == '*' && szText[ 1 ] == ' ' )
               fprintf( yyc, "//%s\n", szText + 1 );
            else if( szText[ 0 ] == '*' )
               fprintf( yyc, "// %s\n", szText + 1 );
            else if( hb_strnicmp( szText, "NOTE ", 5 ) == 0 )
               fprintf( yyc, "// %s\n", szText + 5 );
            else if( hb_strnicmp( szText, "NOTE\t", 5 ) == 0 )
               fprintf( yyc, "// %s\n", szText + 5 );
            else if( szText[ 0 ] == '&' && szText[ 1 ] == '&' )
               fprintf( yyc, "//%s\n", szText + 2 );
            else
               fprintf( yyc, "%s\n", szText );
         }
         break;

      case HB_AST_PPDEFINE:
         {
            /* Try to emit as const if it's a simple name-value define */
            const char * sz = pNode->value.asDefine.szDefine;
            const char * p = sz;
            char szName[ 256 ];
            HB_SIZE n = 0;

            /* Extract name (identifier characters) */
            while( *p && *p != ' ' && *p != '\t' && *p != '(' && n < sizeof( szName ) - 1 )
               szName[ n++ ] = *p++;
            szName[ n ] = '\0';

            /* When gendefines has harvested this file's defines into
               a per-source Const class, the name is already declared
               there; a second inline const would collide. The runtime
               qualifier in hb_csEmitExpr rewrites references to use
               the Const class, so the inline form is redundant too. */
            if( hb_defineMapIsLocalOwned( szName ) )
               break;

            /* Skip whitespace between name and value */
            while( *p == ' ' || *p == '\t' )
               p++;

            if( *p == '(' || *p == '\0' )
            {
               /* Macro with parameters or no value — emit as comment */
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "// #define %s\n", sz );
            }
            else if( *p == '"' || *p == '\'' )
            {
               /* String constant. Harbour string literals have no escape
                  processing (`"\"` is a one-byte backslash), so a C#
                  verbatim string (`@"..."`) is a perfect semantic match:
                  backslash stays literal, only `"` needs doubling. Using
                  a regular string instead would require escaping every
                  `\` and every `"`, which the previous pass-through
                  implementation didn't do at all — producing broken
                  literals for any source-level backslash. */
               char cQuote = *p;
               const char * pInner = p + 1;
               HB_SIZE nInner;
               HB_SIZE i;

               nInner = strlen( pInner );
               if( nInner > 0 && pInner[ nInner - 1 ] == cQuote )
                  nInner--;

               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "const string %s = @\"", szName );
               for( i = 0; i < nInner; i++ )
               {
                  if( pInner[ i ] == '"' )
                     fprintf( yyc, "\"\"" );
                  else
                     fputc( pInner[ i ], yyc );
               }
               fprintf( yyc, "\";\n" );
            }
            else if( ( *p >= '0' && *p <= '9' ) || *p == '-' || *p == '+' )
            {
               /* Numeric constant. Parse just the literal and split off any
                  trailing comment before appending the `m` suffix and `;`
                  — otherwise a `#define X 2 // comment` would round-trip as
                  `const decimal X = 2 // commentm;` where both the suffix
                  and the terminator get swallowed by the line comment. */
               const char * pNumStart = p;
               const char * pNumEnd = p;
               const char * pTrail;
               HB_BOOL fHasDot = HB_FALSE;

               if( *pNumEnd == '+' || *pNumEnd == '-' )
                  pNumEnd++;
               while( *pNumEnd >= '0' && *pNumEnd <= '9' )
                  pNumEnd++;
               if( *pNumEnd == '.' )
               {
                  fHasDot = HB_TRUE;
                  pNumEnd++;
                  while( *pNumEnd >= '0' && *pNumEnd <= '9' )
                     pNumEnd++;
               }

               /* Locate the first non-whitespace after the literal — if it
                  starts a comment, emit it after the statement terminator. */
               pTrail = pNumEnd;
               while( *pTrail == ' ' || *pTrail == '\t' )
                  pTrail++;
               if( ! ( pTrail[ 0 ] == '/' &&
                       ( pTrail[ 1 ] == '/' || pTrail[ 1 ] == '*' ) ) )
                  pTrail = NULL;

               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "const decimal %s = %.*s%s;",
                        szName,
                        ( int )( pNumEnd - pNumStart ), pNumStart,
                        fHasDot ? "m" : "" );
               if( pTrail )
                  fprintf( yyc, " %s\n", pTrail );
               else
                  fprintf( yyc, "\n" );
            }
            else if( hb_stricmp( p, ".T." ) == 0 || hb_stricmp( p, ".F." ) == 0 )
            {
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "const bool %s = %s;\n", szName,
                        hb_stricmp( p, ".T." ) == 0 ? "true" : "false" );
            }
            else
            {
               /* Complex expression — emit as comment */
               hb_csEmitIndent( yyc, iIndent );
               fprintf( yyc, "// #define %s\n", sz );
            }
         }
         break;

      case HB_AST_CLASSMETHOD:
         /* Method marker node — skip in C# (handled by class emitter) */
         break;

      case HB_AST_BLOCK:
         hb_csEmitBlock( pNode, yyc, iIndent );
         break;

      default:
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "/* unhandled AST node type %d */\n", pNode->type );
         break;
   }
}

/* Whether sz, what follows `name = ` in a statement's C#, is one value
   and its `;` */
static HB_BOOL hb_csOneValue( const char * sz )
{
   int iDepth = 0;
   const char * p;

   for( p = sz; *p; p++ )
   {
      if( *p == '"' || *p == '\'' )
      {
         char cQuote = *p;
         for( p++; *p && *p != cQuote; p++ )
            if( *p == '\\' && p[ 1 ] )
               p++;
         if( ! *p )
            return HB_FALSE;
      }
      else if( *p == '(' || *p == '{' || *p == '[' )
         iDepth++;
      else if( *p == ')' || *p == '}' || *p == ']' )
      {
         if( --iDepth < 0 )
            return HB_FALSE;
      }
      else if( *p == ';' && iDepth == 0 )
         return strcmp( p, ";\n" ) == 0;
   }
   return HB_FALSE;
}

/* pStmt assigns pV's LOCAL (pV->fJoin): one declaration `T name = value;`
   (`var` for a `new` of T) when its C# is the one assignment `name =
   value;`, else the declaration and then the statement. FALSE where the
   statement could not be captured. */
static HB_BOOL hb_csEmitJoined( HB_CS_SCVAR * pV, PHB_AST_NODE pStmt, FILE * yyc,
                                int iIndent )
{
   char *       szText = hb_csCaptureNode( pStmt, iIndent );
   const char * szName = pV->szName;
   HB_SIZE      nName = strlen( szName );
   const char * p;
   int          i;

   if( ! szText )
      return HB_FALSE;
   for( p = szText, i = 0; i < iIndent * 4 && *p == ' '; i++ )
      p++;
   if( i == iIndent * 4 && strncmp( p, szName, nName ) == 0 &&
       strncmp( p + nName, " = ", 3 ) == 0 && hb_csOneValue( p + nName + 3 ) )
   {
      HB_SIZE nValue = strlen( p + nName + 3 ) - 2;      /* less `;\n` */
      char *  szValue = ( char * ) hb_xgrab( nValue + 1 );
      char    szCsType[ 512 ];

      memcpy( szValue, p + nName + 3, nValue );
      szValue[ nValue ] = '\0';
      hb_strncpy( szCsType, hb_csTypeMap( hb_csLocalDeclType( pV->pLocal ) ),
                  sizeof( szCsType ) - 1 );
      hb_csEmitIndent( yyc, iIndent );
      fprintf( yyc, "%s %s = %s;\n",
               hb_csInitIsNewOf( szValue, szCsType ) ? "var" : szCsType,
               szName, szValue );
      hb_xfree( szValue );
   }
   else
   {
      hb_csEmitLocalDecl( pV->pLocal, yyc, iIndent );
      fputs( szText, yyc );
   }
   hb_xfree( szText );
   return HB_TRUE;
}

/* pStmt, a statement of pBlock, after the LOCALs declared just before it
   (hb_csScopeAnalyse), the gap before it above them; the LOCAL it
   assigns joined to it */
static void hb_csEmitStmtIn( PHB_AST_NODE pBlock, PHB_AST_NODE pStmt, FILE * yyc,
                             int iIndent )
{
   HB_CS_SCVAR * pJoin = NULL;
   HB_BOOL       fFirst = HB_TRUE;
   int           i;

   for( i = 0; s_sc.fActive && i < s_sc.iCount; i++ )
   {
      HB_CS_SCVAR * pV = &s_sc.aVar[ i ];
      if( pV->iKind != HB_CS_SC_BLOCK || pV->pBlock != pBlock || pV->pFirst != pStmt )
         continue;
      if( fFirst )
      {
         hb_csEmitBlankLines( yyc, pStmt->iLine );
         fFirst = HB_FALSE;
      }
      if( pV->fJoin )
         pJoin = pV;
      else
         hb_csEmitLocalDecl( pV->pLocal, yyc, iIndent );
   }
   if( pJoin && hb_csEmitJoined( pJoin, pStmt, yyc, iIndent ) )
      return;
   if( pJoin )
      hb_csEmitLocalDecl( pJoin->pLocal, yyc, iIndent );
   hb_csEmitNode( pStmt, yyc, iIndent );
}

/* Emit all statements in a block */
static void hb_csEmitBlock( PHB_AST_NODE pBlock, FILE * yyc, int iIndent )
{
   PHB_AST_NODE pStmt;

   if( ! pBlock )
      return;

   if( pBlock->type == HB_AST_BLOCK )
   {
      pStmt = pBlock->value.asBlock.pFirst;
      while( pStmt )
      {
         hb_csEmitStmtIn( pBlock, pStmt, yyc, iIndent );
         pStmt = pStmt->pNext;
      }
   }
   else
      hb_csEmitStmtIn( pBlock, pBlock, yyc, iIndent );
}

/* ---- Class and method collection structures ---- */

typedef struct _HB_CS_METHOD
{
   PHB_AST_NODE         pFunc;
   PHB_HFUNC            pCompFunc;
   struct _HB_CS_METHOD * pNext;
} HB_CS_METHOD;

typedef struct _HB_CS_CLASS
{
   const char *          szName;
   PHB_AST_NODE          pClassNode;
   HB_CS_METHOD *        pMethods;
   HB_CS_METHOD *        pMethodsLast;
   HB_BOOL               fDynamic;     /* class uses ::&(name) — needs DynamicObject */
   struct _HB_CS_CLASS * pNext;
} HB_CS_CLASS;

/* Check if an expression tree contains a ::&(name) macro send to Self.
   Used to flag classes whose instances need DynamicObject; a macro send
   to another object (`::oOrmTable:&(cField)`) is that object's business,
   as hbreftab.c's detection says too. */
static HB_BOOL hb_csExprHasMacroSend( PHB_EXPR pExpr )
{
   if( ! pExpr ) return HB_FALSE;
   switch( pExpr->ExprType )
   {
      case HB_ET_SEND:
         if( pExpr->value.asMessage.pMessage &&
             pExpr->value.asMessage.pMessage->ExprType == HB_ET_MACRO &&
             pExpr->value.asMessage.pObject &&
             ( pExpr->value.asMessage.pObject->ExprType == HB_ET_SELF ||
               ( pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
                 hb_stricmp( pExpr->value.asMessage.pObject->value.asSymbol.name,
                             "Self" ) == 0 ) ) )
            return HB_TRUE;
         if( hb_csExprHasMacroSend( pExpr->value.asMessage.pObject ) )
            return HB_TRUE;
         if( hb_csExprHasMacroSend( pExpr->value.asMessage.pParms ) )
            return HB_TRUE;
         break;
      case HB_ET_LIST: case HB_ET_ARGLIST: case HB_ET_MACROARGLIST:
      {
         PHB_EXPR p = pExpr->value.asList.pExprList;
         while( p ) { if( hb_csExprHasMacroSend( p ) ) return HB_TRUE; p = p->pNext; }
         break;
      }
      default:
         if( pExpr->ExprType >= HB_EO_ASSIGN && pExpr->ExprType <= HB_EO_PREDEC )
         {
            if( hb_csExprHasMacroSend( pExpr->value.asOperator.pLeft ) ) return HB_TRUE;
            if( hb_csExprHasMacroSend( pExpr->value.asOperator.pRight ) ) return HB_TRUE;
         }
         break;
   }
   return HB_FALSE;
}

static HB_BOOL hb_csBlockHasMacroSend( PHB_AST_NODE pBlock )
{
   PHB_AST_NODE pStmt;
   if( ! pBlock )
      return HB_FALSE;
   if( pBlock->type != HB_AST_BLOCK )
      return HB_FALSE;
   pStmt = pBlock->value.asBlock.pFirst;
   while( pStmt )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            if( hb_csExprHasMacroSend( pStmt->value.asExprStmt.pExpr ) )
               return HB_TRUE;
            break;
         case HB_AST_RETURN:
            if( hb_csExprHasMacroSend( pStmt->value.asReturn.pExpr ) )
               return HB_TRUE;
            break;
         case HB_AST_IF:
            if( hb_csExprHasMacroSend( pStmt->value.asIf.pCondition ) )
               return HB_TRUE;
            if( hb_csBlockHasMacroSend( pStmt->value.asIf.pThen ) )
               return HB_TRUE;
            break;
         case HB_AST_DOWHILE:
            if( hb_csBlockHasMacroSend( pStmt->value.asWhile.pBody ) )
               return HB_TRUE;
            break;
         case HB_AST_FOR:
            if( hb_csBlockHasMacroSend( pStmt->value.asFor.pBody ) )
               return HB_TRUE;
            break;
         case HB_AST_FOREACH:
            if( hb_csBlockHasMacroSend( pStmt->value.asForEach.pBody ) )
               return HB_TRUE;
            break;
         default:
            break;
      }
      pStmt = pStmt->pNext;
   }
   return HB_FALSE;
}

/* Does pExpr read an enumerator message (`x:__enumKey()`) on the FOR
   EACH variable szVar? */
static HB_BOOL hb_csExprUsesEnumMsg( PHB_EXPR pExpr, const char * szVar )
{
   if( ! pExpr )
      return HB_FALSE;
   for( ; pExpr; pExpr = pExpr->pNext )
   {
      switch( pExpr->ExprType )
      {
         case HB_ET_SEND:
            if( pExpr->value.asMessage.szMessage &&
                hb_strnicmp( pExpr->value.asMessage.szMessage, "__enum", 6 ) == 0 &&
                pExpr->value.asMessage.pObject &&
                pExpr->value.asMessage.pObject->ExprType == HB_ET_VARIABLE &&
                hb_stricmp( pExpr->value.asMessage.pObject->value.asSymbol.name,
                            szVar ) == 0 )
               return HB_TRUE;
            if( hb_csExprUsesEnumMsg( pExpr->value.asMessage.pObject, szVar ) ||
                hb_csExprUsesEnumMsg( pExpr->value.asMessage.pParms, szVar ) )
               return HB_TRUE;
            break;
         case HB_ET_FUNCALL:
            if( hb_csExprUsesEnumMsg( pExpr->value.asFunCall.pParms, szVar ) )
               return HB_TRUE;
            break;
         case HB_ET_LIST: case HB_ET_ARGLIST: case HB_ET_MACROARGLIST:
         case HB_ET_ARRAYAT: case HB_ET_IIF:
            if( hb_csExprUsesEnumMsg( pExpr->value.asList.pExprList, szVar ) )
               return HB_TRUE;
            break;
         default:
            if( pExpr->ExprType >= HB_EO_ASSIGN && pExpr->ExprType <= HB_EO_PREDEC )
            {
               if( hb_csExprUsesEnumMsg( pExpr->value.asOperator.pLeft, szVar ) ||
                   hb_csExprUsesEnumMsg( pExpr->value.asOperator.pRight, szVar ) )
                  return HB_TRUE;
            }
            break;
      }
   }
   return HB_FALSE;
}

static HB_BOOL hb_csBlockUsesEnumMsg( PHB_AST_NODE pBlock, const char * szVar )
{
   PHB_AST_NODE pStmt;
   if( ! pBlock || pBlock->type != HB_AST_BLOCK || ! szVar )
      return HB_FALSE;
   for( pStmt = pBlock->value.asBlock.pFirst; pStmt; pStmt = pStmt->pNext )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            if( hb_csExprUsesEnumMsg( pStmt->value.asExprStmt.pExpr, szVar ) )
               return HB_TRUE;
            break;
         case HB_AST_RETURN:
            if( hb_csExprUsesEnumMsg( pStmt->value.asReturn.pExpr, szVar ) )
               return HB_TRUE;
            break;
         case HB_AST_QOUT: case HB_AST_QQOUT:
            if( hb_csExprUsesEnumMsg( pStmt->value.asQOut.pExprList, szVar ) )
               return HB_TRUE;
            break;
         case HB_AST_IF:
         {
            PHB_AST_NODE pE;
            if( hb_csExprUsesEnumMsg( pStmt->value.asIf.pCondition, szVar ) ||
                hb_csBlockUsesEnumMsg( pStmt->value.asIf.pThen, szVar ) ||
                hb_csBlockUsesEnumMsg( pStmt->value.asIf.pElse, szVar ) )
               return HB_TRUE;
            for( pE = pStmt->value.asIf.pElseIfs; pE; pE = pE->pNext )
               if( hb_csExprUsesEnumMsg( pE->value.asElseIf.pCondition, szVar ) ||
                   hb_csBlockUsesEnumMsg( pE->value.asElseIf.pBody, szVar ) )
                  return HB_TRUE;
            break;
         }
         case HB_AST_DOWHILE:
            if( hb_csExprUsesEnumMsg( pStmt->value.asWhile.pCondition, szVar ) ||
                hb_csBlockUsesEnumMsg( pStmt->value.asWhile.pBody, szVar ) )
               return HB_TRUE;
            break;
         case HB_AST_FOR:
            if( hb_csBlockUsesEnumMsg( pStmt->value.asFor.pBody, szVar ) )
               return HB_TRUE;
            break;
         case HB_AST_FOREACH:
            if( hb_csBlockUsesEnumMsg( pStmt->value.asForEach.pBody, szVar ) )
               return HB_TRUE;
            break;
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE pC;
            for( pC = pStmt->value.asDoCase.pCases; pC; pC = pC->pNext )
               if( hb_csExprUsesEnumMsg( pC->value.asCase.pCondition, szVar ) ||
                   hb_csBlockUsesEnumMsg( pC->value.asCase.pBody, szVar ) )
                  return HB_TRUE;
            if( hb_csBlockUsesEnumMsg( pStmt->value.asDoCase.pOtherwise, szVar ) )
               return HB_TRUE;
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE pC;
            for( pC = pStmt->value.asSwitch.pCases; pC; pC = pC->pNext )
               if( hb_csBlockUsesEnumMsg( pC->value.asCase.pBody, szVar ) )
                  return HB_TRUE;
            if( hb_csBlockUsesEnumMsg( pStmt->value.asSwitch.pDefault, szVar ) )
               return HB_TRUE;
            break;
         }
         default:
            break;
      }
   }
   return HB_FALSE;
}

/* The enumerable of a FOR EACH: HbRuntime.HbEnumValues. Harbour hands
   out a hash's VALUES and a string's characters as one-character strings
   (C# iterating a Dictionary hands out pairs, a string chars), and walks
   an array by index against its length at each step, so the loop sees an
   element it adds; a C# foreach over a List<dynamic> would throw when the
   body grows it. */
static void hb_csEmitForEachSource( PHB_EXPR pEnum, int iDir, FILE * yyc )
{
   fprintf( yyc, "%s(", hb_csRuntime( "HbEnumValues" ) );
   hb_csEmitExpr( pEnum, yyc, HB_FALSE );
   fprintf( yyc, "%s)", iDir < 0 ? ", true" : "" );
}

/* `x:__enumKey()` / `x:__enumValue()` on a FOR EACH variable the pair
   form is active for: read the pair. Other enumerator messages are
   left to the ordinary send path. */
static HB_BOOL hb_csEmitEnumPairMsg( PHB_EXPR pExpr, FILE * yyc )
{
   const char * szMsg = pExpr->value.asMessage.szMessage;
   PHB_EXPR pObj = pExpr->value.asMessage.pObject;
   int i;
   if( ! szMsg || hb_strnicmp( szMsg, "__enum", 6 ) != 0 ||
       ! pObj || pObj->ExprType != HB_ET_VARIABLE )
      return HB_FALSE;
   for( i = s_iEnumPairDepth - 1; i >= 0; i-- )
      if( hb_stricmp( s_aEnumPairVar[ i ], pObj->value.asSymbol.name ) == 0 )
         break;
   if( i < 0 )
      return HB_FALSE;
   if( hb_stricmp( szMsg, "__enumKey" ) == 0 )
      fprintf( yyc, "__hb_kv_%s.Key", s_aEnumPairVar[ i ] );
   else if( hb_stricmp( szMsg, "__enumValue" ) == 0 )
      fprintf( yyc, "__hb_kv_%s.Value", s_aEnumPairVar[ i ] );
   else
      return HB_FALSE;
   return HB_TRUE;
}

/* Emit a translated INLINE expression as statements: Harbour's
   `(a, b, c)` sequence evaluates a, b, c in order and yields c, so each
   top-level comma-separated part becomes a statement and the last is
   returned when fReturnLast. A plain expression is one statement. */
static void hb_csEmitInlineStatements( const char * szExpr, HB_BOOL fReturnLast,
                                       FILE * yyc )
{
   const char * q = szExpr;
   int          depth = 0;
   HB_BOOL      fInStr = HB_FALSE;
   char         cStrQ = '\0';
   const char * pStart = q;
   HB_BOOL      fLast = HB_FALSE;
   while( ! fLast )
   {
      char c = *q;
      if( c == '\0' )
         fLast = HB_TRUE;
      if( fInStr )
      {
         if( c == cStrQ )
            fInStr = HB_FALSE;
      }
      else if( c == '"' || c == '\'' )
      {
         fInStr = HB_TRUE;
         cStrQ = c;
      }
      else if( c == '(' || c == '[' || c == '{' )
         depth++;
      else if( c == ')' || c == ']' || c == '}' )
         depth--;
      if( fLast || ( c == ',' && depth == 0 && ! fInStr ) )
      {
         int nLen = ( int ) ( q - pStart );
         while( nLen > 0 && ( pStart[ 0 ] == ' ' || pStart[ 0 ] == '\t' ) )
         {
            pStart++;
            nLen--;
         }
         if( fLast && fReturnLast )
            fprintf( yyc, "return %.*s; ", nLen, pStart );
         else
            fprintf( yyc, "%.*s; ", nLen, pStart );
         pStart = q + 1;
      }
      if( ! fLast )
         q++;
   }
}

/* An ACCESS / ASSIGN pair with INLINE bodies emits as a property with
   real accessors — an auto-property would drop the bodies. `pGet` /
   `pSet` may each be NULL. The body goes through the inline text
   translator, as an INLINE method's does; a setter binds its declared
   parameter to `value` first. */
static void hb_csEmitInlineProperty( const char * szScope, const char * szCsType,
                                     const char * szName, PHB_AST_NODE pGet,
                                     PHB_AST_NODE pSet, FILE * yyc )
{
   const char * szGet = pGet ? pGet->value.asClassData.szInit : NULL;
   const char * szSet = pSet ? pSet->value.asClassData.szInit : NULL;
   fprintf( yyc, "%s %s %s {", szScope, szCsType, szName );
   if( pGet )
   {
      if( szGet )
      {
         fprintf( yyc, " get { " );
         hb_csEmitInlineStatements( hb_csTranslateInline( szGet, NULL ), HB_TRUE, yyc );
         fprintf( yyc, "}" );
      }
      else
         fprintf( yyc, " get => default;" );
   }
   if( pSet )
   {
      if( szSet )
      {
         const char * szParm = pSet->value.asClassData.szParams;
         fprintf( yyc, " set { " );
         if( szParm && *szParm )
            fprintf( yyc, "dynamic %s = value; ", szParm );
         hb_csEmitInlineStatements( hb_csTranslateInline( szSet, szParm ), HB_FALSE, yyc );
         fprintf( yyc, "}" );
      }
      else
         fprintf( yyc, " set { }" );
   }
   fprintf( yyc, " }" );
}

/* A hard integer disqualifier as a right-hand side: a division, a
   power, a fractional literal. Mirrors Pass 2.5's rule for locals. */
static HB_BOOL hb_csExprIsFractional( PHB_EXPR p )
{
   return p && ( p->ExprType == HB_EO_DIV || p->ExprType == HB_EO_POWER ||
                 ( p->ExprType == HB_ET_NUMERIC &&
                   p->value.asNum.NumType != HB_ET_LONG ) );
}

/* Integer demotion of file STATICs: a write of a hard disqualifier into
   a STATIC the registry holds as INTEGER makes it NUMERIC. Any function
   of the file counts — the declaration's initialiser alone typed it. */
static void hb_csIntDemoteExpr( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return;
   switch( pExpr->ExprType )
   {
      case HB_ET_FUNCALL:
         hb_csIntDemoteExpr( pExpr->value.asFunCall.pParms );
         break;
      case HB_ET_SEND:
         hb_csIntDemoteExpr( pExpr->value.asMessage.pObject );
         hb_csIntDemoteExpr( pExpr->value.asMessage.pParms );
         break;
      case HB_ET_LIST: case HB_ET_ARGLIST: case HB_ET_MACROARGLIST:
      case HB_ET_ARRAYAT: case HB_ET_IIF:
      {
         PHB_EXPR p;
         for( p = pExpr->value.asList.pExprList; p; p = p->pNext )
            hb_csIntDemoteExpr( p );
         break;
      }
      default:
         if( pExpr->ExprType >= HB_EO_ASSIGN && pExpr->ExprType <= HB_EO_PREDEC )
         {
            PHB_EXPR pL = pExpr->value.asOperator.pLeft;
            PHB_EXPR pR = pExpr->value.asOperator.pRight;
            if( pL && pL->ExprType == HB_ET_VARIABLE &&
                hb_csIsFileStatic( pL->value.asSymbol.name ) )
            {
               const char * szT = hb_csFileStaticType( pL->value.asSymbol.name );
               if( szT && hb_stricmp( szT, "INTEGER" ) == 0 &&
                   ( pExpr->ExprType == HB_EO_DIVEQ ||
                     pExpr->ExprType == HB_EO_EXPEQ ||
                     ( hb_csIsIntWriteOp( pExpr->ExprType ) &&
                       hb_csExprIsFractional( pR ) ) ) )
                  hb_csSetFileStaticType( pL->value.asSymbol.name, "NUMERIC" );
            }
            hb_csIntDemoteExpr( pL );
            hb_csIntDemoteExpr( pR );
         }
         break;
   }
}

static void hb_csIntDemoteBlock( PHB_AST_NODE pBlock )
{
   PHB_AST_NODE pStmt;
   if( ! pBlock || pBlock->type != HB_AST_BLOCK )
      return;
   for( pStmt = pBlock->value.asBlock.pFirst; pStmt; pStmt = pStmt->pNext )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            hb_csIntDemoteExpr( pStmt->value.asExprStmt.pExpr );
            break;
         case HB_AST_RETURN:
            hb_csIntDemoteExpr( pStmt->value.asReturn.pExpr );
            break;
         case HB_AST_LOCAL: case HB_AST_STATIC:
         case HB_AST_PUBLIC: case HB_AST_PRIVATE:
            hb_csIntDemoteExpr( pStmt->value.asVar.pInit );
            break;
         case HB_AST_IF:
         {
            PHB_AST_NODE pE;
            hb_csIntDemoteExpr( pStmt->value.asIf.pCondition );
            hb_csIntDemoteBlock( pStmt->value.asIf.pThen );
            for( pE = pStmt->value.asIf.pElseIfs; pE; pE = pE->pNext )
            {
               hb_csIntDemoteExpr( pE->value.asElseIf.pCondition );
               hb_csIntDemoteBlock( pE->value.asElseIf.pBody );
            }
            hb_csIntDemoteBlock( pStmt->value.asIf.pElse );
            break;
         }
         case HB_AST_DOWHILE:
            hb_csIntDemoteExpr( pStmt->value.asWhile.pCondition );
            hb_csIntDemoteBlock( pStmt->value.asWhile.pBody );
            break;
         case HB_AST_FOR:
            hb_csIntDemoteExpr( pStmt->value.asFor.pStart );
            hb_csIntDemoteExpr( pStmt->value.asFor.pEnd );
            hb_csIntDemoteExpr( pStmt->value.asFor.pStep );
            hb_csIntDemoteBlock( pStmt->value.asFor.pBody );
            break;
         case HB_AST_FOREACH:
            hb_csIntDemoteExpr( pStmt->value.asForEach.pEnum );
            hb_csIntDemoteBlock( pStmt->value.asForEach.pBody );
            break;
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE pC;
            for( pC = pStmt->value.asDoCase.pCases; pC; pC = pC->pNext )
            {
               hb_csIntDemoteExpr( pC->value.asCase.pCondition );
               hb_csIntDemoteBlock( pC->value.asCase.pBody );
            }
            hb_csIntDemoteBlock( pStmt->value.asDoCase.pOtherwise );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE pC;
            hb_csIntDemoteExpr( pStmt->value.asSwitch.pSwitch );
            for( pC = pStmt->value.asSwitch.pCases; pC; pC = pC->pNext )
            {
               hb_csIntDemoteExpr( pC->value.asCase.pCondition );
               hb_csIntDemoteBlock( pC->value.asCase.pBody );
            }
            hb_csIntDemoteBlock( pStmt->value.asSwitch.pDefault );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_csIntDemoteBlock( pStmt->value.asSeq.pBody );
            hb_csIntDemoteBlock( pStmt->value.asSeq.pRecover );
            hb_csIntDemoteBlock( pStmt->value.asSeq.pAlways );
            break;
         case HB_AST_WITHOBJECT:
            hb_csIntDemoteBlock( pStmt->value.asWithObj.pBody );
            break;
         default:
            break;
      }
   }
}

/* Find class entry by name (case-insensitive) */
static HB_CS_CLASS * hb_csFindClass( HB_CS_CLASS * pList, const char * szName )
{
   while( pList )
   {
      if( hb_stricmp( pList->szName, szName ) == 0 )
         return pList;
      pList = pList->pNext;
   }
   return NULL;
}

/* Add a method to a class entry */
static void hb_csAddMethod( HB_CS_CLASS * pClass, PHB_AST_NODE pFunc,
                             PHB_HFUNC pCompFunc )
{
   HB_CS_METHOD * pMethod = ( HB_CS_METHOD * ) hb_xgrab( sizeof( HB_CS_METHOD ) );
   pMethod->pFunc = pFunc;
   pMethod->pCompFunc = pCompFunc;
   pMethod->pNext = NULL;
   if( pClass->pMethodsLast )
   {
      pClass->pMethodsLast->pNext = pMethod;
      pClass->pMethodsLast = pMethod;
   }
   else
      pClass->pMethods = pClass->pMethodsLast = pMethod;
}

/* Free class/method collection */
static void hb_csFreeClasses( HB_CS_CLASS * pList )
{
   while( pList )
   {
      HB_CS_CLASS * pNext = pList->pNext;
      HB_CS_METHOD * pMethod = pList->pMethods;
      while( pMethod )
      {
         HB_CS_METHOD * pMNext = pMethod->pNext;
         hb_xfree( pMethod );
         pMethod = pMNext;
      }
      hb_xfree( pList );
      pList = pNext;
   }
}

/* ---- virtual / override -------------------------------------------------
   Harbour dispatches a message on the receiver's own class, so a method
   that redeclares an inherited one must be `override` in C#, never a
   hide: through a TestSuite-typed reference Harbour calls
   OrmTestSuite:New(), and C# would call TestSuite.New() (CS0108 on the
   test suites' parameterless New()). Every class method is therefore
   emitted `virtual`, and one an ancestor declares with the SAME C#
   signature is emitted `override` instead. A redeclaration with
   different parameters is an ordinary overload and needs neither, so
   the comparison is exact — arity, varargs spread, per-slot ref /
   nilable / type, and the return type — with anything unknown read as
   `dynamic`, which is what the signature emission prints for it. */

static HB_BOOL hb_csRowSigMatches( const char * szChild, const char * szAnc )
{
   int iChild = hb_refTabParamCount( s_pRefTab, szChild );
   int iAnc   = hb_refTabParamCount( s_pRefTab, szAnc );
   int i;

   if( iAnc < 0 || iChild < 0 || iChild != iAnc )
      return HB_FALSE;
   if( ( hb_refTabIsVariadic( s_pRefTab, szChild ) ||
         hb_refTabIsCalledVarargs( s_pRefTab, szChild ) ) !=
       ( hb_refTabIsVariadic( s_pRefTab, szAnc ) ||
         hb_refTabIsCalledVarargs( s_pRefTab, szAnc ) ) )
      return HB_FALSE;
   for( i = 0; i < iChild; i++ )
   {
      const HB_REFPARAM * pC = hb_refTabParam( s_pRefTab, szChild, i );
      const HB_REFPARAM * pA = hb_refTabParam( s_pRefTab, szAnc, i );
      const char * szC = ( pC && pC->szType ) ? pC->szType : "USUAL";
      const char * szA = ( pA && pA->szType ) ? pA->szType : "USUAL";

      if( hb_refTabIsRef( s_pRefTab, szChild, i ) !=
          hb_refTabIsRef( s_pRefTab, szAnc, i ) )
         return HB_FALSE;
      if( hb_refTabIsNilable( s_pRefTab, szChild, i ) !=
          hb_refTabIsNilable( s_pRefTab, szAnc, i ) )
         return HB_FALSE;
      if( hb_stricmp( szC, szA ) != 0 )
         return HB_FALSE;
   }
   return HB_TRUE;
}

/* Does szChild name a class descended from szAnc? Both are C# type
   names as hb_csTypeMap prints them, so only a class walks anywhere. */
static HB_BOOL hb_csClassDerivesFrom( const char * szChild, const char * szAnc )
{
   const char * szUp;
   int iDepth;

   if( ! s_pRefTab || ! szChild || ! szAnc ||
       ! hb_refTabIsClass( s_pRefTab, szChild ) ||
       ! hb_refTabIsClass( s_pRefTab, szAnc ) )
      return HB_FALSE;
   szUp = hb_refTabClassParent( s_pRefTab, szChild );
   for( iDepth = 0; szUp && *szUp && iDepth < 16; iDepth++ )
   {
      if( hb_stricmp( szUp, szAnc ) == 0 )
         return HB_TRUE;
      szUp = hb_refTabClassParent( s_pRefTab, szUp );
   }
   return HB_FALSE;
}

/* "override " when an ancestor class declares the identical signature,
   else "virtual ". s_szCurrentClass / s_szCurrentFunc are the method's
   own class and reftab key, set by the caller. */
static const char * hb_csMethodInherit( const char * szMethod,
                                        const char * szRetType,
                                        HB_BOOL fProcedure )
{
   char szChildRet[ 128 ];
   const char * szAnc;
   int iDepth;

   if( ! szMethod || ! *szMethod || ! s_pRefTab || ! *s_szCurrentClass )
      return "virtual ";

   hb_strncpy( szChildRet,
               fProcedure ? "void"
                          : ( szRetType ? hb_csTypeMap( szRetType ) : "dynamic" ),
               sizeof( szChildRet ) - 1 );

   szAnc = hb_refTabClassParent( s_pRefTab, s_szCurrentClass );
   for( iDepth = 0; szAnc && *szAnc && iDepth < 16; iDepth++ )
   {
      char szMangled[ 256 ];
      char szKey[ 256 ];

      hb_snprintf( szMangled, sizeof( szMangled ), "%s__%s", szAnc, szMethod );
      hb_strncpy( szKey, hb_refTabMethodKey( szAnc, szMangled ),
                  sizeof( szKey ) - 1 );
      if( hb_refTabParamCount( s_pRefTab, szKey ) >= 0 )
      {
         /* The nearest ancestor that declares the name decides: same
            shape and return type is an override, anything else is a
            hide the emitter leaves alone. */
         if( hb_csRowSigMatches( s_szCurrentFunc, szKey ) )
         {
            const char * szAncRet = hb_refTabReturnType( s_pRefTab, szKey );
            const char * szAncCs =
               szAncRet ? hb_csTypeMap( szAncRet ) : "dynamic";
            /* C# lets an override narrow its return type, which is how
               a Self-returning method works out: the ancestor's is its
               class and the child's the child's. */
            if( strcmp( szChildRet, szAncCs ) == 0 ||
                hb_csClassDerivesFrom( szChildRet, szAncCs ) )
               return "override ";
         }
         return "virtual ";
      }
      szAnc = hb_refTabClassParent( s_pRefTab, szAnc );
   }
   return "virtual ";
}

/* Emit a C# class method body */
/* The spelling the class declaration gives a method. Harbour pairs
   `METHOD COMMIT() CLASS SQLtTable` with the declared `METHOD Commit()` in
   any case; C# names are exact, and every send is written in the
   declaration's spelling, so the definition takes it too (a model's
   oTable:Commit() was CS1061 against the emitted COMMIT()). */
static const char * hb_csDeclaredMethodName( const char * szClass,
                                             const char * szMethod )
{
   PHB_AST_NODE pStmt;

   if( ! szClass || ! szMethod )
      return szMethod;
   for( pStmt = s_pClassList; pStmt; pStmt = pStmt->pNext )
   {
      if( pStmt->type == HB_AST_CLASS && pStmt->value.asClass.szName &&
          hb_stricmp( pStmt->value.asClass.szName, szClass ) == 0 )
      {
         PHB_AST_NODE pMember;
         for( pMember = pStmt->value.asClass.pMembers; pMember;
              pMember = pMember->pNext )
            if( pMember->type == HB_AST_CLASSMETHOD &&
                pMember->value.asClassMethod.szName &&
                hb_stricmp( pMember->value.asClassMethod.szName, szMethod ) == 0 )
               return pMember->value.asClassMethod.szName;
         break;
      }
   }
   return szMethod;
}

static void hb_csEmitMethodBody( PHB_AST_NODE pFunc, PHB_HFUNC pCompFunc,
                                  FILE * yyc, int iIndent )
{
   PHB_HVAR pVar;
   HB_USHORT nParam = 0;
   const char * szRetType = NULL;
   PHB_AST_NODE pFirstStmt = NULL;
   HB_BOOL fProcedure = HB_FALSE;
   HB_BOOL fMethodSpread = HB_FALSE;

   /* Get CLASSMETHOD marker */
   if( pFunc->value.asFunc.pBody &&
       pFunc->value.asFunc.pBody->type == HB_AST_BLOCK )
      pFirstStmt = pFunc->value.asFunc.pBody->value.asBlock.pFirst;

   /* Run type propagation under the method's reftab key, as the scan does
      (hbreftab.c): the key seeds the parameters with their slot types and
      names the class Self is (hb_csEmitFunc says why). Copied: the key is
      hb_refTabMethodKey's static buffer, which the inference reuses. */
   if( pFunc->value.asFunc.pBody )
   {
      char szKeyBuf[ 256 ];
      const char * szKey = hb_refTabMethodKey(
         ( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD )
            ? pFirstStmt->value.asClassMethod.szClass : NULL,
         pFunc->value.asFunc.szName );
      szKeyBuf[ 0 ] = '\0';
      if( szKey )
         hb_strncpy( szKeyBuf, szKey, sizeof( szKeyBuf ) - 1 );
      szRetType = hb_astPropagate( pFunc, s_pClassList, s_pRefTab,
                                   szKeyBuf[ 0 ] ? szKeyBuf : NULL,
                                   s_pCompCtx ? s_pCompCtx->currModule : NULL );
   }

   if( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD )
      fProcedure = pFirstStmt->value.asClassMethod.fProcedure;

   /* The AST function's szName is mangled as `<Class>__<Method>` by
      hb_compMethodParse so class methods don't collide with same-name
      free functions in the compiler's function table. The emitters
      want the real method name from the CLASSMETHOD marker; fall
      back to the mangled name only if (unexpectedly) no marker is
      present. */
   {
      const char * szClass =
         ( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD )
            ? pFirstStmt->value.asClassMethod.szClass
            : NULL;
      /* The reftab keys methods as `<Class>::<Class>__<Method>` — its
         Pass-1 scan builds the key from the AST function's mangled
         name (hbreftab.c). Build the lookup key the same way: using
         the marker's *real* method name yields `<Class>::<Method>`,
         which misses the method's own entry and can case-insensitively
         collide with a same-named file-static free function. */
      const char * szKey =
         hb_refTabMethodKey( szClass, pFunc->value.asFunc.szName );
      hb_csLocalTypeReset();
      hb_csParamAliasReset();
      s_iShimDepth = 0;
      hb_strncpy( s_szCurrentFunc, szKey, sizeof( s_szCurrentFunc ) - 1 );
      hb_strncpy( s_szCurrentClass, szClass ? szClass : "",
                  sizeof( s_szCurrentClass ) - 1 );
      /* A method that returns Self, or Self and NIL, returns its own
         class: the body already emits `return this` (and `return null`,
         which a class-typed return takes), where the inference alone
         says OBJECT, emitted as dynamic. Harbour's constructors, its
         chaining methods and the device classes' Init() are the
         population. The scan records the same type on the row, so a call
         site reads it too (hb_csSendCsType, hbtypes' SEND inference).
         `X():New()` is unaffected: the emitter already casts it to X,
         which is what makes an inherited New() safe here. */
      if( ! fProcedure && szClass && ! pFunc->value.asFunc.szDeclType &&
          hb_astReturnsSelfOrNil( pFunc->value.asFunc.pBody ) )
      {
         const char * szCanon = s_pRefTab
            ? hb_refTabClassCanonName( s_pRefTab, szClass ) : NULL;
         szRetType = szCanon ? szCanon : szClass;
      }
   }
   s_pCurrentFuncNode = pFunc;
   /* Method-body STATICs are scoped to the method's function. */
   s_szStaticScope = pFunc->value.asFunc.szName;

   /* Emit method signature */
   hb_csEmitIndent( yyc, iIndent );
   fprintf( yyc, "public " );
   if( ! fProcedure && pCompFunc->wParamCount == 0 &&
       pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD &&
       pFirstStmt->value.asClassMethod.szName &&
       hb_stricmp( pFirstStmt->value.asClassMethod.szName, "ToString" ) == 0 )
   {
      /* A parameterless METHOD ToString() is object.ToString() in C#
         — every class has one — so it is an override, spelled the way
         object spells it and returning string (CS0114, posclass.prg). */
      fprintf( yyc, "override string ToString(" );
      s_fVoidFunc = HB_FALSE;
      s_szRetHbType = NULL;
   }
   else
   {
      const char * szDeclName =
         ( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD )
            ? hb_csDeclaredMethodName( pFirstStmt->value.asClassMethod.szClass,
                                       pFirstStmt->value.asClassMethod.szName )
            : NULL;
      fprintf( yyc, "%s",
               hb_csMethodInherit( szDeclName, szRetType, fProcedure ) );
      if( fProcedure )
      {
         fprintf( yyc, "void" );
         s_fVoidFunc = HB_TRUE;
         s_szRetHbType = NULL;
      }
      else
      {
         if( szRetType )
            fprintf( yyc, "%s", hb_csTypeMap( szRetType ) );
         else
            fprintf( yyc, "dynamic" );
         s_fVoidFunc = HB_FALSE;
         s_szRetHbType = szRetType;
      }
      fprintf( yyc, " %s%s(", szDeclName ? szDeclName : pFunc->value.asFunc.szName,
               hb_csTypeParamList( pFunc, ( int ) pCompFunc->wParamCount ) );
   }

   /* Parameters */
   pVar = pFunc->value.asFunc.pParams;
   {
      /* Method entries are keyed `<Class>::<Class>__<Method>`; build
         the key from the AST function's mangled name to match the
         reftab Pass-1 scan (see the szKey note above). */
      const char * szClassName =
         ( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD )
            ? pFirstStmt->value.asClassMethod.szClass
            : NULL;
      char szKeyBuf[ 256 ];
      const char * szMethName =
         hb_refTabMethodKey( szClassName, pFunc->value.asFunc.szName );
      hb_strncpy( szKeyBuf, szMethName, sizeof( szKeyBuf ) - 1 );
      szMethName = szKeyBuf;

      {
         int iPos = 0;
         int iLastRef = -1;
         int k;

         for( k = 0; k < ( int ) pCompFunc->wParamCount; k++ )
            if( hb_refTabIsRef( s_pRefTab, szMethName, k ) )
               iLastRef = k;

         /* Variadic method (`METHOD Foo(...)`, or a body that uses
            `{ ... }` / bare `...`): widen the signature to `params
            dynamic[] hbva`, and re-bind any named params from the
            array in the body below. Skipped when a slot is by-ref —
            C# `params` can't combine with `ref`. Mirrors hb_csEmitFunc. */
         fMethodSpread =
            ( hb_refTabIsCalledVarargs( s_pRefTab, szMethName ) ||
              hb_refTabIsVariadic      ( s_pRefTab, szMethName ) ) &&
            iLastRef < 0;
         s_fCurrentSpread = fMethodSpread;

         if( fMethodSpread )
            fprintf( yyc, "params dynamic[] hbva" );
         else while( pVar && nParam < pCompFunc->wParamCount )
         {
            HB_BOOL fThisRef     = hb_refTabIsRef( s_pRefTab, szMethName, iPos );
            HB_BOOL fThisNilable = hb_refTabIsNilable( s_pRefTab, szMethName, iPos );
            const HB_REFPARAM * pP =
               hb_refTabParam( s_pRefTab, szMethName, iPos );
            /* By-ref array slot the callee never reassigns → plain List<dynamic>. */
            if( fThisRef && hb_csParamElidesArrayRef( szMethName, iPos ) )
               fThisRef = HB_FALSE;
            const char * szSlotType = NULL;
            if( pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
               szSlotType = pP->szType;
            if( ! szSlotType )
               szSlotType = hb_astInferType( pVar->szName, NULL );
            /* the body sees the parameter's type, as a function's does:
               a write into an `i` parameter is cast, a read of one needs
               no cast into a long */
            hb_csLocalTypeSet( pVar->szName, szSlotType );

            if( nParam > 0 )
               fprintf( yyc, ", " );
            if( fThisRef )
               fprintf( yyc, "ref " );
            {
               /* A non-constant declared default makes the slot nullable
                  at the boundary (hb_csBoundaryParamDefault). */
               PHB_EXPR pBoundary = fThisRef ? NULL :
                  hb_csBoundaryParamDefault( pFunc, szMethName, iPos,
                                             pVar->szName );
               HB_BOOL fNullable = fThisNilable || pBoundary != NULL;
               if( pBoundary )
                  hb_csParamAliasName( pVar->szName );
               fprintf( yyc, "%s%s %s",
                        hb_csTypeMap( szSlotType ),
                        fNullable ? "?" : "",
                        pVar->szName );
               if( ! fThisRef && iPos > iLastRef )
               {
                  PHB_EXPR pDef = hb_csLiftedParamDefault(
                     pFunc, szMethName, iPos, pVar->szName );
                  if( pDef )
                  {
                     fprintf( yyc, " = " );
                     hb_csEmitExpr( pDef, yyc, HB_FALSE );
                  }
                  else
                     fprintf( yyc, fNullable ? " = null" : " = default" );
               }
            }
            nParam++;
            iPos++;
            pVar = pVar->pNext;
         }
      }
   }
   fprintf( yyc, ")\n" );

   /* Method body */
   hb_csEmitIndent( yyc, iIndent );
   fprintf( yyc, "{\n" );
   s_iLastLine = 0;
   /* Variadic method widened to `params dynamic[] hbva`: re-bind any
      named params declared before `...` from the array so body
      references keep working. A pure `(...)` method has no named
      params, so this emits nothing. */
   if( fMethodSpread )
   {
      PHB_HVAR pSlot = pFunc->value.asFunc.pParams;
      int k = 0;
      while( pSlot && k < ( int ) pCompFunc->wParamCount )
      {
         hb_csEmitIndent( yyc, iIndent + 1 );
         fprintf( yyc, "dynamic %s = hbva.Length > %d ? hbva[%d] : null;\n",
                  pSlot->szName, k, k );
         pSlot = pSlot->pNext;
         k++;
      }
   }
   if( pFunc->value.asFunc.pBody )
   {
      if( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD &&
          pFunc->value.asFunc.pBody->type == HB_AST_BLOCK )
      {
         /* Skip CLASSMETHOD marker. The final RETURN no path reaches is
            dropped here too (it was only on the marker-less path, so a
            method ending in a `return`/`throw` BEGINCSHARP block kept
            an unreachable `return this;`, CS0162 — test107's Tenfold). */
         PHB_AST_NODE pStmt = pFirstStmt->pNext;
         s_pDroppedReturn = hb_csDroppedFinalReturn( pFunc->value.asFunc.pBody );
         hb_csDaAnalyse( pFunc->value.asFunc.pBody );
         hb_csScopeAnalyse( pFunc->value.asFunc.pBody );
         while( pStmt )
         {
            hb_csEmitStmtIn( pFunc->value.asFunc.pBody, pStmt, yyc, iIndent + 1 );
            pStmt = pStmt->pNext;
         }
         s_pDroppedReturn = NULL;
         s_da.fActive = HB_FALSE;
         s_sc.fActive = HB_FALSE;
      }
      else
         {
         s_pDroppedReturn = hb_csDroppedFinalReturn( pFunc->value.asFunc.pBody );
         hb_csDaAnalyse( pFunc->value.asFunc.pBody );
         hb_csScopeAnalyse( pFunc->value.asFunc.pBody );
         hb_csEmitBlock( pFunc->value.asFunc.pBody, yyc, iIndent + 1 );
         s_pDroppedReturn = NULL;
         s_da.fActive = HB_FALSE;
         s_sc.fActive = HB_FALSE;
      }
   }
   hb_csEmitIndent( yyc, iIndent );
   fprintf( yyc, "}\n" );
   s_szCurrentFunc[ 0 ] = '\0';
   s_szCurrentClass[ 0 ] = '\0';
   s_pCurrentFuncNode = NULL;
   s_fCurrentSpread = HB_FALSE;
   s_szStaticScope = NULL;
}

/* Emit a complete C# class definition */
/* Every HB_AST_CSHARP node in the file-declaration function's body
   (where hb_astAppendToStartup put them), verbatim, each block
   followed by a blank line. */
static void hb_csEmitCSharpBlocks( FILE * yyc )
{
   PHB_AST_NODE pFirst = s_pCompCtx ? s_pCompCtx->ast.pFuncList : NULL;
   PHB_AST_NODE pStmt;

   if( ! pFirst || pFirst->type != HB_AST_FUNCTION ||
       ! pFirst->value.asFunc.pBody ||
       pFirst->value.asFunc.pBody->type != HB_AST_BLOCK )
      return;
   for( pStmt = pFirst->value.asFunc.pBody->value.asBlock.pFirst; pStmt;
        pStmt = pStmt->pNext )
   {
      if( pStmt->type == HB_AST_CSHARP && pStmt->value.asCSharp.szText &&
          ! pStmt->value.asCSharp.fStatement )
      {
         const char * szText = pStmt->value.asCSharp.szText;
         HB_SIZE nLen = strlen( szText );
         fputs( szText, yyc );
         if( nLen == 0 || szText[ nLen - 1 ] != '\n' )
            fputc( '\n', yyc );
         fputc( '\n', yyc );
      }
   }
}

/* True when a #pragma BEGINCSHARP block of this file contains
   `partial class <szName>` (case-sensitive, whole word): that class is
   emitted `partial` so the block's part and the emitted part merge. A
   block extends classes of its own file only. */
static HB_BOOL hb_csClassExtendedByBlock( const char * szName )
{
   PHB_AST_NODE pFirst = s_pCompCtx ? s_pCompCtx->ast.pFuncList : NULL;
   PHB_AST_NODE pStmt;
   HB_SIZE nName;

   if( ! szName || ! pFirst || pFirst->type != HB_AST_FUNCTION ||
       ! pFirst->value.asFunc.pBody ||
       pFirst->value.asFunc.pBody->type != HB_AST_BLOCK )
      return HB_FALSE;
   nName = strlen( szName );
   for( pStmt = pFirst->value.asFunc.pBody->value.asBlock.pFirst; pStmt;
        pStmt = pStmt->pNext )
   {
      const char * p;
      if( pStmt->type != HB_AST_CSHARP || ! pStmt->value.asCSharp.szText ||
          pStmt->value.asCSharp.fStatement )
         continue;
      p = pStmt->value.asCSharp.szText;
      while( ( p = strstr( p, "partial class " ) ) != NULL )
      {
         p += 14;
         while( *p == ' ' || *p == '\t' )
            p++;
         if( strncmp( p, szName, nName ) == 0 &&
             ! ( HB_ISALPHA( ( HB_UCHAR ) p[ nName ] ) ||
                 HB_ISDIGIT( ( HB_UCHAR ) p[ nName ] ) || p[ nName ] == '_' ) )
            return HB_TRUE;
      }
   }
   return HB_FALSE;
}

/* A RECORD (plan C12): a plain sealed class of its fields, in order,
   built by a positional constructor from the `{ … }` literal, and nothing
   else (Alex, 2026-10-17: the array face a base class gave it — an
   indexer, Len(), FOR EACH — was boilerplate on every record). A reader
   reaches a field by name (`aRow.iLen`, from a constant subscript); a
   subscript the scan cannot resolve is W0046, and a record that reaches
   code holding it as `dynamic` is read there once declared. The fields'
   types are the reftab row's (the scan's, declaration or name), the
   AST's when the row is not there yet. */
static void hb_csEmitRecord( PHB_AST_NODE pRecord, FILE * yyc )
{
   const char * szName = pRecord->value.asClass.szName;
   const char * aszField[ 160 ];
   char         aszCs[ 160 ][ 96 ];
   HB_BOOL      afOptional[ 160 ];
   PHB_AST_NODE pMember;
   int n = 0, i;

   for( pMember = pRecord->value.asClass.pMembers; pMember && n < 160;
        pMember = pMember->pNext )
   {
      const HB_REFPARAM * pP;
      const char * szHb = NULL;
      if( pMember->type != HB_AST_CLASSDATA || ! pMember->value.asClassData.szName )
         continue;
      pP = s_pRefTab ? hb_refTabParam( s_pRefTab, szName, n ) : NULL;
      if( pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
         szHb = pP->szType;
      else if( pMember->value.asClassData.szType )
         szHb = hb_astDeclCanon( s_pRefTab, pMember->value.asClassData.szType );
      else
         szHb = hb_astInferType( pMember->value.asClassData.szName, NULL );
      aszField[ n ] = pMember->value.asClassData.szName;
      afOptional[ n ] = pMember->value.asClassData.fOptional;
      hb_strncpy( aszCs[ n ], hb_csTypeMap( szHb ), sizeof( aszCs[ 0 ] ) - 1 );
      n++;
   }

   /* a shape: the runtime's HbShape and a field for each key, in order,
      set by the literal's initialiser or one by one. An OPTIONAL key is
      there once it has a value: a reference is marked [HbOptionalKey] and
      is absent while null; a value (a number, a logical, a date) is a
      property of the key's type over a nullable field `_Key`, which
      HbShape reads, and reading it unset is the bound error Harbour's
      missing key is. */
   if( pRecord->value.asClass.fShape )
   {
      fprintf( yyc, "public sealed class %s : HbShape\n{\n", szName );
      for( i = 0; i < n; i++ )
      {
         const char * szKey = hb_csShapeKeyName( aszField[ i ] );
         HB_BOOL fValue = strcmp( aszCs[ i ], "long" ) == 0 || strcmp( aszCs[ i ], "decimal" ) == 0 ||
                          strcmp( aszCs[ i ], "bool" ) == 0 || strcmp( aszCs[ i ], "DateOnly" ) == 0 ||
                          strcmp( aszCs[ i ], "DateTime" ) == 0;
         if( afOptional[ i ] && fValue )
            fprintf( yyc, "    %s? _%s;\n"
                          "    public %s %s { get => Set( _%s ); set => _%s = value; }\n",
                     aszCs[ i ], aszField[ i ], aszCs[ i ], szKey, aszField[ i ], aszField[ i ] );
         else if( afOptional[ i ] )
            fprintf( yyc, "    [HbOptionalKey] public %s %s;\n", aszCs[ i ], szKey );
         else
            fprintf( yyc, "    public %s %s;\n", aszCs[ i ], szKey );
      }
      fprintf( yyc, "}\n" );
      return;
   }
   fprintf( yyc, "public sealed class %s\n{\n", szName );
   for( i = 0; i < n; i++ )
      fprintf( yyc, "    public %s %s;\n", aszCs[ i ], aszField[ i ] );
   fprintf( yyc, "\n    public %s(", szName );
   for( i = 0; i < n; i++ )
      fprintf( yyc, "%s%s %s", i ? ", " : "", aszCs[ i ], aszField[ i ] );
   fprintf( yyc, ")\n    {\n" );
   for( i = 0; i < n; i++ )
      fprintf( yyc, "        this.%s = %s;\n", aszField[ i ], aszField[ i ] );
   fprintf( yyc, "    }\n}\n" );
}

static void hb_csEmitClass( HB_CS_CLASS * pClass, FILE * yyc )
{
   PHB_AST_NODE pClassNode = pClass->pClassNode;
   PHB_AST_NODE pMember;
   HB_CS_METHOD * pMethod;

   if( pClassNode->value.asClass.fRecord || pClassNode->value.asClass.fShape )
   {
      hb_csEmitRecord( pClassNode, yyc );
      return;
   }

   /* `partial` only when a #pragma BEGINCSHARP block in this file
      extends it — a C# reader should not wonder what the other part is */
   fprintf( yyc, "public %sclass %s",
            hb_csClassExtendedByBlock( pClassNode->value.asClass.szName )
               ? "partial " : "",
            pClassNode->value.asClass.szName );
   /* a root class marks itself a Harbour object (IHbObject, what ValType()
      answers "O" for); a subclass is one through its parent */
   if( pClass->fDynamic && ! pClassNode->value.asClass.szParent )
      fprintf( yyc, " : HbDynamicObject" );
   else if( pClassNode->value.asClass.szParent )
      fprintf( yyc, " : %s", pClassNode->value.asClass.szParent );
   else
      fprintf( yyc, " : IHbObject" );
   fprintf( yyc, "\n{\n" );

   /* Track the class for `Self:classvar` resolution. INLINE method
      bodies and INIT values below are translated textually before any
      hb_csEmitMethodBody runs, so set it here too — not just in the
      method-body emitter. */
   hb_strncpy( s_szCurrentClass, pClassNode->value.asClass.szName,
               sizeof( s_szCurrentClass ) - 1 );
   /* Mirrors the `: HbDynamicObject` condition above: only a dynamic
      class with no parent gets the DynamicObject base, so only there
      can `((dynamic)this)` reach a dictionary-backed member. */
   s_fCurrentClassDynamic =
      pClass->fDynamic && ! pClassNode->value.asClass.szParent;
   s_fCurrentClassFriendly = pClassNode->value.asClass.fFriendly;

   /* Emit DATA members as properties or fields */
   pMember = pClassNode->value.asClass.pMembers;
   while( pMember )
   {
      if( pMember->type == HB_AST_CLASSDATA )
      {
         const char * szType = NULL;
         const char * szScope = hb_csScopeStr( pMember->value.asClassData.iScope );

         if( pMember->value.asClassData.szType )
            /* `VAR o AS CLASS X`: X as its definition spells it */
            szType = hb_astDeclCanon( s_pRefTab, pMember->value.asClassData.szType );
         else if( pMember->value.asClassData.iKind != HB_AST_DATA_ACCESS &&
                  pMember->value.asClassData.iKind != HB_AST_DATA_ASSIGN )
            szType = hb_astInferTypeFromInit( pMember->value.asClassData.szName,
                                               pMember->value.asClassData.szInit );

         hb_csEmitIndent( yyc, 1 );

         /* fField: this branch emits a plain field (no `{ get; set; }`).
            The post-switch terminator block appends `;` and uses the
            field syntax for init. ACCESS/ASSIGN and readonly stay as
            properties — they have method-like behaviour. */
         {
         HB_BOOL fField = HB_FALSE;

         switch( pMember->value.asClassData.iKind )
         {
            case HB_AST_DATA_CLASS:
               /* CLASSDATA — emit as plain static field. Auto-properties
                  ({ get; set; }) can't be passed by-ref (CS0206) which
                  bit objmeminit's bulk LoadStaticField(..., ref X) calls. */
               fField = HB_TRUE;
               fprintf( yyc, "%s static %s %s",
                        szScope,
                        hb_csTypeMap( szType ),
                        pMember->value.asClassData.szName );
               break;

            case HB_AST_DATA_ACCESS:
               {
                  /* Check if there's a matching ASSIGN for this name */
                  PHB_AST_NODE pScan = pMember->pNext;
                  PHB_AST_NODE pAssign = NULL;
                  while( pScan )
                  {
                     if( pScan->type == HB_AST_CLASSDATA &&
                         pScan->value.asClassData.iKind == HB_AST_DATA_ASSIGN &&
                         hb_stricmp( pScan->value.asClassData.szName,
                                     pMember->value.asClassData.szName ) == 0 )
                     {
                        pAssign = pScan;
                        break;
                     }
                     pScan = pScan->pNext;
                  }
                  /* An INLINE body becomes the accessor's body. KNOWN
                     GAP: an ACCESS whose body is a METHOD definition
                     (skipped below) is still an auto-property reading
                     default. */
                  if( pMember->value.asClassData.szInit ||
                      ( pAssign && pAssign->value.asClassData.szInit ) )
                     hb_csEmitInlineProperty( szScope,
                              hb_csTypeMap( szType ? szType : "USUAL" ),
                              pMember->value.asClassData.szName,
                              pMember, pAssign, yyc );
                  else
                     fprintf( yyc, "%s %s %s { get;%s }",
                              szScope,
                              hb_csTypeMap( szType ? szType : "USUAL" ),
                              pMember->value.asClassData.szName,
                              pAssign ? " set;" : "" );
               }
               break;

            case HB_AST_DATA_ASSIGN:
               {
                  /* Skip if there's a matching ACCESS (already emitted with get;set) */
                  PHB_AST_NODE pScan = pClassNode->value.asClass.pMembers;
                  HB_BOOL fHasAccess = HB_FALSE;
                  while( pScan )
                  {
                     if( pScan->type == HB_AST_CLASSDATA &&
                         pScan->value.asClassData.iKind == HB_AST_DATA_ACCESS &&
                         hb_stricmp( pScan->value.asClassData.szName,
                                     pMember->value.asClassData.szName ) == 0 )
                     {
                        fHasAccess = HB_TRUE;
                        break;
                     }
                     pScan = pScan->pNext;
                  }
                  if( fHasAccess )
                  {
                     pMember = pMember->pNext;
                     continue;
                  }
                  if( pMember->value.asClassData.szInit )
                     hb_csEmitInlineProperty( szScope,
                              hb_csTypeMap( szType ? szType : "USUAL" ),
                              pMember->value.asClassData.szName,
                              NULL, pMember, yyc );
                  else
                     fprintf( yyc, "%s %s %s { get; set; }",
                              szScope,
                              hb_csTypeMap( szType ? szType : "USUAL" ),
                              pMember->value.asClassData.szName );
               }
               break;

            default:
               /* Instance DATA — emit as plain field for the same
                  ref-passability reason as CLASSDATA. Readonly DATA is
                  a property anyone reads and only the class hierarchy
                  assigns, as Harbour's READONLY lets the class's own
                  methods assign it: `{ get; }` alone took assignments in
                  a constructor only, and a method setting its own
                  READONLY member (ormsql.prg's InitInstance) was CS0200. */
               if( pMember->value.asClassData.fReadOnly )
                  /* the setter is narrower than the property only when the
                     property is public: C# rejects an accessor repeating
                     the property's own accessibility (CS0273) */
                  fprintf( yyc, "%s %s %s { get; %sset; }",
                           szScope,
                           hb_csTypeMap( szType ),
                           pMember->value.asClassData.szName,
                           strcmp( szScope, "public" ) != 0 ? "" :
                              s_fCurrentClassFriendly ? "protected internal " : "protected " );
               else
               {
                  fField = HB_TRUE;
                  fprintf( yyc, "%s %s %s",
                           szScope,
                           hb_csTypeMap( szType ),
                           pMember->value.asClassData.szName );
               }
               break;
         }

         /* INIT value → default. Field branches need the `;` terminator;
            property branches end at `}` and only need a `;` after the
            init suffix. An `as int` member (source-declared) with a
            non-literal init — typically a `const decimal` define like
            DLGNONE — needs the (int) coercion, same as int-typed
            locals. */
         if( pMember->value.asClassData.szInit &&
             pMember->value.asClassData.iKind != HB_AST_DATA_ACCESS &&
             pMember->value.asClassData.iKind != HB_AST_DATA_ASSIGN )
         {
            const char * szInitCs =
               hb_csTranslateInit( pMember->value.asClassData.szInit );
            HB_BOOL fIntCast = HB_FALSE;
            char szEmpty[ 200 ];
            /* `INIT {}` on a typed list or a FIXED array: the type's empty
               instance, as a local's empty literal is (plan C12) */
            if( szType && strcmp( szInitCs, "new List<dynamic>()" ) == 0 )
            {
               if( hb_astIsTypedList( szType ) )
               {
                  hb_snprintf( szEmpty, sizeof( szEmpty ), "new %s()", hb_csTypeMap( szType ) );
                  szInitCs = szEmpty;
               }
               else if( hb_astIsFixedType( szType ) )
               {
                  hb_snprintf( szEmpty, sizeof( szEmpty ), "System.Array.Empty<%s>()",
                               hb_csTypeMap( hb_astArrayElemType( szType ) ) );
                  szInitCs = szEmpty;
               }
            }
            if( szType && hb_stricmp( hb_csTypeMap( szType ), "long" ) == 0 )
            {
               const char * q = szInitCs;
               if( *q == '-' || *q == '+' )
                  q++;
               fIntCast = ! ( *q >= '0' && *q <= '9' );
               for( ; ! fIntCast && *q; q++ )
                  if( ! ( *q >= '0' && *q <= '9' ) )
                     fIntCast = HB_TRUE;
            }
            if( fIntCast )
               fprintf( yyc, " = (long)(%s);", szInitCs );
            else
               fprintf( yyc, " = %s;", szInitCs );
         }
         else if( fField )
            fprintf( yyc, ";" );

         fprintf( yyc, "\n" );
         }
      }
      pMember = pMember->pNext;
   }

   /* Blank line between properties and methods */
   fprintf( yyc, "\n" );

   /* Emit INLINE method declarations. These are METHOD ... INLINE (expr)
      entries from inside the CLASS...ENDCLASS block; no separate
      implementation appears later. Translate the captured expression
      text into C# and emit as expression-body or block-body depending
      on whether the source uses Harbour's comma-sequence form. */
   pMember = pClassNode->value.asClass.pMembers;
   while( pMember )
   {
      if( pMember->type == HB_AST_CLASSMETHOD &&
          pMember->value.asClassMethod.szInline )
      {
         const char * szScope = hb_csScopeStr(
            pMember->value.asClassMethod.iScope );
         const char * szName  = pMember->value.asClassMethod.szName;
         const char * szParms = pMember->value.asClassMethod.szParams;
         /* Translate first, then check top-level comma on the
            translated output — the raw text still has the outer
            parens that mask the real top-level of the expression.
            The param list rides along so the identifier rewriter
            leaves parameter references untouched. */
         const char * szExpr  =
            hb_csTranslateInline( pMember->value.asClassMethod.szInline,
                                  szParms );
         HB_BOOL      fBlock  = hb_csInlineHasTopLevelComma( szExpr );
         /* `METHOD M() AS <type> INLINE ...` returns its declared type; an
            undeclared one stays dynamic, its expression being text here */
         const char * szRetCs = pMember->value.asClassMethod.szDeclType ?
            hb_csTypeMap( hb_astDeclCanon( s_pRefTab, pMember->value.asClassMethod.szDeclType ) ) : "dynamic";

         if( ! pMember->value.asClassMethod.szDeclType &&
             pMember->value.asClassMethod.szAliasOf )
         {
            /* `MESSAGE Len METHOD StackLen`: what the method returns */
            char szTKey[ 256 ];
            const char * szTRet;
            hb_snprintf( szTKey, sizeof( szTKey ), "%s::%s__%s",
                         pClassNode->value.asClass.szName,
                         pClassNode->value.asClass.szName,
                         pMember->value.asClassMethod.szAliasOf );
            szTRet = hb_refTabReturnType( s_pRefTab, szTKey );
            if( szTRet )
               szRetCs = hb_csTypeMap( szTRet );
         }

         if( pMember->value.asClassMethod.fMessageAlias &&
             ( ! szParms || ! *szParms ) )
         {
            /* `MESSAGE Len METHOD StackLen`: used bare (`o:Len`) on
               typed and dynamic receivers alike, so a property — a
               method group has no value on a dynamic receiver. */
            hb_csEmitIndent( yyc, 1 );
            fprintf( yyc, "%s %s %s => %s;\n", szScope, szRetCs, szName, szExpr );
            pMember = pMember->pNext;
            continue;
         }

         hb_csEmitIndent( yyc, 1 );
         fprintf( yyc, "%s %s %s(", szScope, szRetCs, szName );
         if( szParms && *szParms )
         {
            /* szParams is a comma-separated bare identifier list; each
               is typed by its name, as a method's parameter is
               (`cCondition` a string, `xDefault` dynamic) */
            const char * q = szParms;
            HB_BOOL fFirst = HB_TRUE;
            while( *q )
            {
               const char * pStart;
               char szPName[ 64 ];
               while( *q == ' ' || *q == ',' )
                  q++;
               if( ! *q )
                  break;
               pStart = q;
               while( *q && *q != ',' && *q != ' ' )
                  q++;
               hb_strncpy( szPName, pStart,
                           HB_MIN( ( HB_SIZE ) ( q - pStart ), sizeof( szPName ) - 1 ) );
               if( ! fFirst )
                  fprintf( yyc, ", " );
               fprintf( yyc, "%s %s = default",
                        hb_csTypeMap( hb_astInferType( szPName, NULL ) ), szPName );
               fFirst = HB_FALSE;
            }
         }
         fprintf( yyc, ")" );
         if( fBlock )
         {
            /* Sequence expression: Harbour's `(a, b, c)` evaluates a,
               b, c in order and returns c. Emit as a block that runs
               each as a statement and returns the last. The translator
               already gave us a comma-separated C# expression list. */
            fprintf( yyc, " { " );
            hb_csEmitInlineStatements( szExpr, HB_TRUE, yyc );
            fprintf( yyc, "}\n" );
         }
         else
            fprintf( yyc, " => %s;\n", szExpr );
      }
      pMember = pMember->pNext;
   }

   /* Emit method bodies, skipping ACCESS/ASSIGN implementations */
   pMethod = pClass->pMethods;
   while( pMethod )
   {
      /* The function's szName is mangled `<Class>__<Method>` — read
         the original method name off the CLASSMETHOD marker for the
         ACCESS/ASSIGN collision check. */
      const char * szMethName = pMethod->pFunc->value.asFunc.szName;
      {
         PHB_AST_NODE pFirst =
            ( pMethod->pFunc->value.asFunc.pBody &&
              pMethod->pFunc->value.asFunc.pBody->type == HB_AST_BLOCK )
               ? pMethod->pFunc->value.asFunc.pBody->value.asBlock.pFirst
               : NULL;
         if( pFirst && pFirst->type == HB_AST_CLASSMETHOD &&
             pFirst->value.asClassMethod.szName )
            szMethName = pFirst->value.asClassMethod.szName;
      }
      HB_BOOL fSkipMethod = HB_FALSE;

      /* Check if this method name matches an ACCESS or ASSIGN property */
      pMember = pClassNode->value.asClass.pMembers;
      while( pMember )
      {
         if( pMember->type == HB_AST_CLASSDATA &&
             ( pMember->value.asClassData.iKind == HB_AST_DATA_ACCESS ||
               pMember->value.asClassData.iKind == HB_AST_DATA_ASSIGN ) )
         {
            /* Skip method if name matches ACCESS/ASSIGN property name */
            if( hb_stricmp( szMethName, pMember->value.asClassData.szName ) == 0 )
               fSkipMethod = HB_TRUE;
            /* Skip _Name method (ASSIGN implementation) */
            if( szMethName[ 0 ] == '_' &&
                hb_stricmp( szMethName + 1, pMember->value.asClassData.szName ) == 0 )
               fSkipMethod = HB_TRUE;
         }
         if( fSkipMethod )
            break;
         pMember = pMember->pNext;
      }

      if( ! fSkipMethod )
      {
         hb_csEmitMethodBody( pMethod->pFunc, pMethod->pCompFunc, yyc, 1 );
         if( pMethod->pNext )
            fprintf( yyc, "\n" );
      }
      pMethod = pMethod->pNext;
   }

   /* DESTRUCTOR <method>: Harbour runs it when the object is freed, at
      once when its last reference goes (reference counting) or when the
      collector finds it; C# runs a finalizer when the collector reclaims
      the object, and hb_gcAll() waits for them. RunDestructor keeps an
      error inside it from ending the process, as .NET would. The method
      itself is emitted with the others; the lambda lets one that returns
      a value (ApiWebSocket's Cleanup, a test suite's Teardown) be called
      as an Action. */
   if( pClass->pClassNode && pClass->pClassNode->value.asClass.szDestructor )
      fprintf( yyc, "\n    ~%s() => %s(() => %s());\n", pClass->szName,
               hb_csRuntime( "RunDestructor" ),
               pClass->pClassNode->value.asClass.szDestructor );

   fprintf( yyc, "}\n" );
   s_szCurrentClass[ 0 ] = '\0';
   s_fCurrentClassDynamic = HB_FALSE;
   s_fCurrentClassFriendly = HB_FALSE;
}

/* Emit a standalone function as a static method */
/* ================================================================
 * Hash key-type emit pre-pass
 *
 * File statics live outside any function's type env, so the Pass-2
 * observation in hbtypes.c can't retype their declarations. This
 * pre-pass walks every function body before anything emits:
 *   1. a subscript `FileStatic[idx]` with a known index type upgrades
 *      the static's registry entry (weak HASH → HASHN/HASHC);
 *   2. an assignment `FileStatic := SameFileFunc(...)` where the
 *      static ends up key-typed records a return-key override for the
 *      callee — consulted by hb_csEmitFunc so the factory's C# return
 *      type (and its returned weak-HASH locals) match the field.
 * Runs to a fixed point so evidence found late still feeds statics
 * declared early. Index types are resolved cheaply (literals and
 * Hungarian prefixes) — the full env isn't built here.
 * ================================================================ */
#define HB_CS_RETKEY_MAX 32
static struct { const char * szFunc; const char * szType; }
   s_aRetKeyOvr[ HB_CS_RETKEY_MAX ];
static int s_iRetKeyOvr = 0;

static const char * hb_csRetKeyOverride( const char * szFunc )
{
   int i;
   for( i = 0; i < s_iRetKeyOvr; i++ )
      if( hb_stricmp( s_aRetKeyOvr[ i ].szFunc, szFunc ) == 0 )
         return s_aRetKeyOvr[ i ].szType;
   return NULL;
}

static void hb_csRetKeySet( const char * szFunc, const char * szType )
{
   if( ! szFunc || hb_csRetKeyOverride( szFunc ) ||
       s_iRetKeyOvr >= HB_CS_RETKEY_MAX )
      return;
   s_aRetKeyOvr[ s_iRetKeyOvr ].szFunc = szFunc;
   s_aRetKeyOvr[ s_iRetKeyOvr ].szType = szType;
   s_iRetKeyOvr++;
}

/* Literal or Hungarian-prefix type of a subscript index — no env. */
static const char * hb_csCheapExprType( PHB_EXPR pExpr )
{
   if( ! pExpr )
      return NULL;
   if( pExpr->ExprType == HB_ET_NUMERIC )
      return "NUMERIC";
   if( pExpr->ExprType == HB_ET_STRING )
      return "STRING";
   if( pExpr->ExprType == HB_ET_VARIABLE )
      return hb_astInferType( pExpr->value.asSymbol.name, NULL );
   return NULL;
}

static void hb_csHashScanExpr( PHB_EXPR pExpr, HB_BOOL * pfChanged )
{
   if( ! pExpr )
      return;

   switch( pExpr->ExprType )
   {
      case HB_ET_ARRAYAT:
      {
         PHB_EXPR pBase = pExpr->value.asList.pExprList;
         PHB_EXPR pIdx  = pExpr->value.asList.pIndex;
         const char * szName = NULL;
         if( pBase && pBase->ExprType == HB_ET_VARIABLE )
            szName = pBase->value.asSymbol.name;
         else if( pBase && pBase->ExprType == HB_ET_ALIASVAR &&
                  pBase->value.asAlias.pVar &&
                  pBase->value.asAlias.pVar->ExprType == HB_ET_VARIABLE )
            /* implicit MEMVAR->name wrap of a file-static reference */
            szName = pBase->value.asAlias.pVar->value.asSymbol.name;
         if( szName && hb_csIsFileStatic( szName ) )
         {
            const char * szCur = hb_csFileStaticType( szName );
            if( ! szCur )
               szCur = hb_astInferType( szName, NULL );
            if( szCur && hb_stricmp( szCur, "HASH" ) == 0 )
            {
               const char * szIdx = hb_csCheapExprType( pIdx );
               const char * szKeyed = NULL;
               if( szIdx && hb_stricmp( szIdx, "NUMERIC" ) == 0 )
                  szKeyed = "HASHN";
               else if( szIdx && hb_stricmp( szIdx, "STRING" ) == 0 )
                  szKeyed = "HASHC";
               if( szKeyed )
               {
                  hb_csSetFileStaticType( szName, szKeyed );
                  *pfChanged = HB_TRUE;
               }
            }
         }
         hb_csHashScanExpr( pBase, pfChanged );
         hb_csHashScanExpr( pIdx,  pfChanged );
         break;
      }

      case HB_EO_ASSIGN:
      {
         PHB_EXPR pLhs = pExpr->value.asOperator.pLeft;
         PHB_EXPR pRhs = pExpr->value.asOperator.pRight;
         if( pLhs && pLhs->ExprType == HB_ET_VARIABLE &&
             pRhs && pRhs->ExprType == HB_ET_FUNCALL &&
             pRhs->value.asFunCall.pFunName &&
             pRhs->value.asFunCall.pFunName->ExprType == HB_ET_FUNNAME &&
             hb_csIsFileStatic( pLhs->value.asSymbol.name ) )
         {
            const char * szT =
               hb_csFileStaticType( pLhs->value.asSymbol.name );
            if( szT && hb_astIsHashFamily( szT ) &&
                hb_stricmp( szT, "HASH" ) != 0 )
               hb_csRetKeySet(
                  pRhs->value.asFunCall.pFunName->value.asSymbol.name,
                  szT );
         }
         hb_csHashScanExpr( pLhs, pfChanged );
         hb_csHashScanExpr( pRhs, pfChanged );
         break;
      }

      case HB_ET_FUNCALL:
         hb_csHashScanExpr( pExpr->value.asFunCall.pParms, pfChanged );
         break;

      case HB_ET_SEND:
         hb_csHashScanExpr( pExpr->value.asMessage.pObject, pfChanged );
         hb_csHashScanExpr( pExpr->value.asMessage.pParms,  pfChanged );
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
            hb_csHashScanExpr( p, pfChanged );
            p = p->pNext;
         }
         break;
      }

      case HB_ET_CODEBLOCK:
      {
         PHB_EXPR p = pExpr->value.asCodeblock.pExprList;
         while( p )
         {
            hb_csHashScanExpr( p, pfChanged );
            p = p->pNext;
         }
         break;
      }

      default:
         if( pExpr->ExprType >= HB_EO_POSTINC )
         {
            hb_csHashScanExpr( pExpr->value.asOperator.pLeft,  pfChanged );
            hb_csHashScanExpr( pExpr->value.asOperator.pRight, pfChanged );
         }
         break;
   }
}

static void hb_csHashScanBlock( PHB_AST_NODE pNode, HB_BOOL * pfChanged )
{
   PHB_AST_NODE pStmt;

   if( ! pNode || pNode->type != HB_AST_BLOCK )
      return;

   pStmt = pNode->value.asBlock.pFirst;
   while( pStmt )
   {
      switch( pStmt->type )
      {
         case HB_AST_EXPRSTMT:
            hb_csHashScanExpr( pStmt->value.asExprStmt.pExpr, pfChanged );
            break;
         case HB_AST_RETURN:
            hb_csHashScanExpr( pStmt->value.asReturn.pExpr, pfChanged );
            break;
         case HB_AST_QOUT:
         case HB_AST_QQOUT:
            hb_csHashScanExpr( pStmt->value.asQOut.pExprList, pfChanged );
            break;
         case HB_AST_LOCAL:
         case HB_AST_STATIC:
         case HB_AST_PUBLIC:
         case HB_AST_PRIVATE:
            hb_csHashScanExpr( pStmt->value.asVar.pInit, pfChanged );
            break;
         case HB_AST_IF:
            hb_csHashScanExpr( pStmt->value.asIf.pCondition, pfChanged );
            hb_csHashScanBlock( pStmt->value.asIf.pThen, pfChanged );
            {
               PHB_AST_NODE p = pStmt->value.asIf.pElseIfs;
               while( p )
               {
                  hb_csHashScanExpr( p->value.asElseIf.pCondition, pfChanged );
                  hb_csHashScanBlock( p->value.asElseIf.pBody, pfChanged );
                  p = p->pNext;
               }
            }
            hb_csHashScanBlock( pStmt->value.asIf.pElse, pfChanged );
            break;
         case HB_AST_DOWHILE:
            hb_csHashScanExpr( pStmt->value.asWhile.pCondition, pfChanged );
            hb_csHashScanBlock( pStmt->value.asWhile.pBody, pfChanged );
            break;
         case HB_AST_FOR:
            hb_csHashScanExpr( pStmt->value.asFor.pStart, pfChanged );
            hb_csHashScanExpr( pStmt->value.asFor.pEnd,   pfChanged );
            hb_csHashScanExpr( pStmt->value.asFor.pStep,  pfChanged );
            hb_csHashScanBlock( pStmt->value.asFor.pBody, pfChanged );
            break;
         case HB_AST_FOREACH:
            hb_csHashScanExpr( pStmt->value.asForEach.pEnum, pfChanged );
            hb_csHashScanBlock( pStmt->value.asForEach.pBody, pfChanged );
            break;
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE p = pStmt->value.asDoCase.pCases;
            while( p )
            {
               hb_csHashScanExpr( p->value.asCase.pCondition, pfChanged );
               hb_csHashScanBlock( p->value.asCase.pBody, pfChanged );
               p = p->pNext;
            }
            hb_csHashScanBlock( pStmt->value.asDoCase.pOtherwise, pfChanged );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE p = pStmt->value.asSwitch.pCases;
            hb_csHashScanExpr( pStmt->value.asSwitch.pSwitch, pfChanged );
            while( p )
            {
               hb_csHashScanExpr( p->value.asCase.pCondition, pfChanged );
               hb_csHashScanBlock( p->value.asCase.pBody, pfChanged );
               p = p->pNext;
            }
            hb_csHashScanBlock( pStmt->value.asSwitch.pDefault, pfChanged );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_csHashScanBlock( pStmt->value.asSeq.pBody, pfChanged );
            hb_csHashScanBlock( pStmt->value.asSeq.pRecover, pfChanged );
            hb_csHashScanBlock( pStmt->value.asSeq.pAlways, pfChanged );
            break;
         case HB_AST_WITHOBJECT:
            hb_csHashScanExpr( pStmt->value.asWithObj.pObject, pfChanged );
            hb_csHashScanBlock( pStmt->value.asWithObj.pBody, pfChanged );
            break;
         default:
            break;
      }
      pStmt = pStmt->pNext;
   }
}

/* Retype the weak-HASH locals a function RETURNs when its return key
   type was overridden — the declaration must match the new signature.
   Nested RETURNs are walked; only bare `RETURN <var>` shapes count. */
static void hb_csCollectReturnVars( PHB_AST_NODE pNode,
                                    const char ** pszNames, int * piCount,
                                    int iMax );

static void hb_csAliasReturnedHashLocals( PHB_AST_NODE pBody,
                                          const char * szKeyed )
{
   const char * aszNames[ 16 ];
   int iCount = 0, i;
   PHB_AST_NODE pStmt;

   hb_csCollectReturnVars( pBody, aszNames, &iCount, 16 );
   if( ! iCount || ! pBody || pBody->type != HB_AST_BLOCK )
      return;

   pStmt = pBody->value.asBlock.pFirst;
   while( pStmt )
   {
      if( ( pStmt->type == HB_AST_LOCAL || pStmt->type == HB_AST_STATIC ) &&
          pStmt->value.asVar.szName )
      {
         for( i = 0; i < iCount; i++ )
         {
            if( hb_stricmp( pStmt->value.asVar.szName, aszNames[ i ] ) == 0 )
            {
               const char * szCur = pStmt->value.asVar.szAlias
                  ? pStmt->value.asVar.szAlias
                  : hb_astInferType( pStmt->value.asVar.szName,
                                     pStmt->value.asVar.pInit );
               if( szCur && hb_stricmp( szCur, "HASH" ) == 0 )
                  pStmt->value.asVar.szAlias = szKeyed;
            }
         }
      }
      pStmt = pStmt->pNext;
   }
}

static void hb_csCollectReturnVars( PHB_AST_NODE pNode,
                                    const char ** pszNames, int * piCount,
                                    int iMax )
{
   PHB_AST_NODE pStmt;

   if( ! pNode || pNode->type != HB_AST_BLOCK )
      return;

   pStmt = pNode->value.asBlock.pFirst;
   while( pStmt && *piCount < iMax )
   {
      switch( pStmt->type )
      {
         case HB_AST_RETURN:
            if( pStmt->value.asReturn.pExpr &&
                pStmt->value.asReturn.pExpr->ExprType == HB_ET_VARIABLE )
               pszNames[ ( *piCount )++ ] =
                  pStmt->value.asReturn.pExpr->value.asSymbol.name;
            break;
         case HB_AST_IF:
            hb_csCollectReturnVars( pStmt->value.asIf.pThen, pszNames, piCount, iMax );
            {
               PHB_AST_NODE p = pStmt->value.asIf.pElseIfs;
               while( p )
               {
                  hb_csCollectReturnVars( p->value.asElseIf.pBody, pszNames, piCount, iMax );
                  p = p->pNext;
               }
            }
            hb_csCollectReturnVars( pStmt->value.asIf.pElse, pszNames, piCount, iMax );
            break;
         case HB_AST_DOWHILE:
            hb_csCollectReturnVars( pStmt->value.asWhile.pBody, pszNames, piCount, iMax );
            break;
         case HB_AST_FOR:
            hb_csCollectReturnVars( pStmt->value.asFor.pBody, pszNames, piCount, iMax );
            break;
         case HB_AST_FOREACH:
            hb_csCollectReturnVars( pStmt->value.asForEach.pBody, pszNames, piCount, iMax );
            break;
         case HB_AST_DOCASE:
         {
            PHB_AST_NODE p = pStmt->value.asDoCase.pCases;
            while( p )
            {
               hb_csCollectReturnVars( p->value.asCase.pBody, pszNames, piCount, iMax );
               p = p->pNext;
            }
            hb_csCollectReturnVars( pStmt->value.asDoCase.pOtherwise, pszNames, piCount, iMax );
            break;
         }
         case HB_AST_SWITCH:
         {
            PHB_AST_NODE p = pStmt->value.asSwitch.pCases;
            while( p )
            {
               hb_csCollectReturnVars( p->value.asCase.pBody, pszNames, piCount, iMax );
               p = p->pNext;
            }
            hb_csCollectReturnVars( pStmt->value.asSwitch.pDefault, pszNames, piCount, iMax );
            break;
         }
         case HB_AST_BEGINSEQ:
            hb_csCollectReturnVars( pStmt->value.asSeq.pBody, pszNames, piCount, iMax );
            hb_csCollectReturnVars( pStmt->value.asSeq.pRecover, pszNames, piCount, iMax );
            hb_csCollectReturnVars( pStmt->value.asSeq.pAlways, pszNames, piCount, iMax );
            break;
         default:
            break;
      }
      pStmt = pStmt->pNext;
   }
}

/* A generic function's type parameters as C# writes them after its name,
   `<T>` or `<T, U>`; "" for any other routine (hb_astFuncTypeParams) */
static const char * hb_csTypeParamList( PHB_AST_NODE pFunc, int nParams )
{
   static char s_szList[ 3 * HB_AST_TYPEPARAMS + 2 ];
   char szParams[ HB_AST_TYPEPARAMS + 1 ];
   int i, n = 0;

   hb_astFuncTypeParams( pFunc, nParams, szParams );
   if( ! szParams[ 0 ] )
      return "";
   s_szList[ n++ ] = '<';
   for( i = 0; szParams[ i ]; i++ )
   {
      if( i )
      {
         s_szList[ n++ ] = ',';
         s_szList[ n++ ] = ' ';
      }
      s_szList[ n++ ] = szParams[ i ];
   }
   s_szList[ n++ ] = '>';
   s_szList[ n ] = '\0';
   return s_szList;
}

static void hb_csEmitFunc( PHB_AST_NODE pFunc, PHB_HFUNC pCompFunc,
                            FILE * yyc, int iIndent )
{
   PHB_HVAR pVar;
   HB_USHORT nParam = 0;
   const char * szRetType = NULL;
   HB_BOOL fIsMain = HB_FALSE;

   /* Run type propagation under the function's reftab key, as the scan
      does (hbreftab.c): the key seeds the parameters with their slot
      types, which the signature below declares. Without it a parameter
      was unknown here, and screensetup.prg's `nClkPanel :=
      PanelDefault( oPOSStatus )` (a function returning INTEGER) retyped
      the decimal parameter as long: ClerkPanel() returned long where the
      scan recorded NUMERIC, and the assignment did not compile. */
   if( pFunc->value.asFunc.pBody )
   {
      char szKeyBuf[ 256 ];
      szRetType = hb_astPropagate( pFunc, s_pClassList, s_pRefTab,
                                   hb_csFuncRefKey( pFunc->value.asFunc.szName,
                                                    szKeyBuf, sizeof( szKeyBuf ) ),
                                   s_pCompCtx ? s_pCompCtx->currModule : NULL );
   }

   /* Return-key override from the hash pre-pass: this function's
      result lands in a key-typed hash static (e.g. a CreateLangHash-
      style factory whose own keys are macro-built and untypeable).
      The signature and the returned weak-HASH locals both adopt the
      assignment target's key type so the C# assignment compiles. */
   if( szRetType && hb_stricmp( szRetType, "HASH" ) == 0 )
   {
      const char * szOvr =
         hb_csRetKeyOverride( pFunc->value.asFunc.szName );
      if( szOvr )
      {
         szRetType = szOvr;
         hb_csAliasReturnedHashLocals( pFunc->value.asFunc.pBody, szOvr );
      }
   }

   /* Detect Main entry point */
   if( hb_stricmp( pFunc->value.asFunc.szName, "Main" ) == 0 )
      fIsMain = HB_TRUE;

   /* Track current function for nilable-parameter lookups in IF/IIF
      condition emission. A file-static gets its <FileBase>::<Name>
      reftab key so it doesn't read a same-named global's entry. */
   {
      char szKeyBuf[ 256 ];
      hb_csLocalTypeReset();
      hb_csParamAliasReset();
      s_iShimDepth = 0;
      hb_strncpy( s_szCurrentFunc,
                  hb_csFuncRefKey( pFunc->value.asFunc.szName,
                                   szKeyBuf, sizeof( szKeyBuf ) ),
                  sizeof( s_szCurrentFunc ) - 1 );
   }
   s_pCurrentFuncNode = pFunc;
   /* Static-registry scope: this function's own STATICs resolve ahead
      of the file-scope ones while its body emits. */
   s_szStaticScope = ( pFunc == s_pFileDeclFunc )
      ? NULL : pFunc->value.asFunc.szName;

   /* Emit blank line if gap */
   if( pFunc->iLine > 0 && s_iLastLine > 0 && pFunc->iLine > s_iLastLine + 1 )
      fprintf( yyc, "\n" );
   s_iLastLine = pFunc->iLine;

   hb_csEmitIndent( yyc, iIndent );
   fprintf( yyc, "public static " );

   if( pFunc->value.asFunc.fProcedure || fIsMain )
   {
      fprintf( yyc, "void" );
      s_fVoidFunc = HB_TRUE;
      s_szRetHbType = NULL;
   }
   else
   {
      if( szRetType )
         fprintf( yyc, "%s", hb_csTypeMap( szRetType ) );
      else
         fprintf( yyc, "dynamic" );
      s_fVoidFunc = HB_FALSE;
      s_szRetHbType = szRetType;
   }

   {
      /* Mangle STATIC FUNCTION / STATIC PROCEDURE names with the file
         base so two files each declaring the same static name don't
         collide under the merged partial class Program. Main is always
         global. Call sites in this file resolve the same mangled name
         via hb_csMangleStaticFunc at HB_ET_FUNCALL emit time. */
      char szMangledBuf[ 256 ];
      const char * szEmitName = fIsMain ? "Main"
         : hb_csMangleStaticFunc( pFunc->value.asFunc.szName,
                                   szMangledBuf, sizeof( szMangledBuf ) );
      fprintf( yyc, " %s%s(", szEmitName,
               hb_csTypeParamList( pFunc, ( int ) pCompFunc->wParamCount ) );
   }

   /* Parameters */
   if( fIsMain )
   {
      /* Main gets string[] args if no params declared */
      if( ! pFunc->value.asFunc.pParams || pCompFunc->wParamCount == 0 )
         fprintf( yyc, "string[] args" );
   }

   pVar = pFunc->value.asFunc.pParams;
   {
      /* Main is an entry point — no defaults. For everything else,
         all parameters after the last ref-marked one get `= default`,
         so callers can omit trailing args. Ref params can't carry
         defaults (C# rule), which is why we use "after the last ref"
         as the cutoff for the optional tail. */
      char szFnKeyBuf[ 256 ];
      const char * szFnName = fIsMain ? "Main"
         : hb_csFuncRefKey( pFunc->value.asFunc.szName,
                            szFnKeyBuf, sizeof( szFnKeyBuf ) );
      int iPos = 0;
      int iLastRef = -1;
      HB_BOOL fWantDefaults = ! fIsMain;
      /* A callee reached via `...` spread from a codeblock gets its
         signature widened to `params dynamic[] hbva`. Same for a
         self-declared variadic: `function Foo(...)` (with body using
         `{ ... }` or bare `...`) that has no named params. The
         original param names (if any) are re-bound from the array
         inside the body so existing body references keep working.
         Skipped when any slot is by-ref (C# `params` can't combine
         with `ref`) — those calls fall back to reflection. */
      HB_BOOL fSpread = ! fIsMain &&
                        ( hb_refTabIsCalledVarargs( s_pRefTab, szFnName ) ||
                          hb_refTabIsVariadic      ( s_pRefTab, szFnName ) );

      if( fWantDefaults )
      {
         int k;
         for( k = 0; k < ( int ) pCompFunc->wParamCount; k++ )
            if( hb_refTabIsRef( s_pRefTab, szFnName, k ) )
               iLastRef = k;
      }

      if( fSpread && iLastRef >= 0 )
         fSpread = HB_FALSE;  /* ref-taking callee: keep typed signature */
      s_fCurrentSpread = fSpread;

      if( fSpread )
      {
         if( fIsMain )
            fprintf( yyc, ", " );
         fprintf( yyc, "params dynamic[] hbva" );
         nParam = pCompFunc->wParamCount;  /* skip normal param loop */
         pVar = NULL;
      }

      while( pVar && nParam < pCompFunc->wParamCount )
      {
         HB_BOOL fThisRef     = hb_refTabIsRef( s_pRefTab, szFnName, iPos );
         HB_BOOL fThisNilable = hb_refTabIsNilable( s_pRefTab, szFnName, iPos );
         /* A by-ref array slot the callee never reassigns emits as a plain
            `List<dynamic>` — element mutation propagates without `ref`. */
         if( fThisRef && hb_csParamElidesArrayRef( szFnName, iPos ) )
            fThisRef = HB_FALSE;
         /* Prefer the table's per-slot type (which may have been
            refined from call sites in other files); only fall back to
            Hungarian inference if the table has nothing useful. */
         const HB_REFPARAM * pP =
            hb_refTabParam( s_pRefTab, szFnName, iPos );
         const char * szSlotType = NULL;
         if( pP && pP->szType && hb_stricmp( pP->szType, "USUAL" ) != 0 )
            szSlotType = pP->szType;
         if( ! szSlotType )
            szSlotType = hb_astInferType( pVar->szName, NULL );

         /* Register the param in the local-type map (reset just above,
            before the body walk) so member-typed emission — the (long)
            write coercion into AS INTEGER members, ORM field lookups —
            sees a class-typed receiver arriving as a parameter, e.g.
            SetTableHeader(oTransaction, ...). Without this only
            self-constructed objects were typed. */
         hb_csLocalTypeSet( pVar->szName, szSlotType );

         if( nParam > 0 || fIsMain )
            fprintf( yyc, ", " );
         if( fThisRef )
            fprintf( yyc, "ref " );
         {
            /* A non-constant declared default makes the slot nullable at
               the boundary (hb_csBoundaryParamDefault); the body is
               normalised where the DEFAULT stands. */
            PHB_EXPR pBoundary = fThisRef ? NULL :
               hb_csBoundaryParamDefault( pFunc, szFnName, iPos,
                                          pVar->szName );
            HB_BOOL fNullable = fThisNilable || pBoundary != NULL;
            if( pBoundary )
               hb_csParamAliasName( pVar->szName );
            fprintf( yyc, "%s%s %s",
                     hb_csTypeMap( szSlotType ),
                     fNullable ? "?" : "",
                     pVar->szName );
            if( fWantDefaults && ! fThisRef && iPos > iLastRef )
            {
               /* A `DEFAULT p TO <const>` in the body is the declared
                  default of a strict value slot (hb_csLiftedParamDefault).
                  Otherwise nilable and boundary params default to null
                  (preserves Harbour NIL semantics); non-nilable
                  strongly-typed params get the value-type zero via
                  `default`. */
               PHB_EXPR pDef = hb_csLiftedParamDefault(
                  pFunc, szFnName, iPos, pVar->szName );
               if( pDef )
               {
                  fprintf( yyc, " = " );
                  hb_csEmitExpr( pDef, yyc, HB_FALSE );
               }
               else
                  fprintf( yyc, fNullable ? " = null" : " = default" );
            }
         }
         nParam++;
         iPos++;
         pVar = pVar->pNext;
      }
   }
   fprintf( yyc, ")\n" );

   hb_csEmitIndent( yyc, iIndent );
   fprintf( yyc, "{\n" );
   s_iLastLine = 0;
   /* If the signature was widened to `params dynamic[] hbva` above,
      re-bind the original named params from the array so references
      in the body keep working. s_fCurrentSpread is that decision —
      made under the function's reftab key, which for a file-static
      function is `file::func`; re-deriving it here from the bare name
      found no row for those and left their names unbound (CS0103,
      trace.prg's PlatformDebug). */
   if( s_fCurrentSpread )
   {
      PHB_HVAR pSlot = pFunc->value.asFunc.pParams;
      int k = 0;
      while( pSlot && k < ( int ) pCompFunc->wParamCount )
      {
         hb_csEmitIndent( yyc, iIndent + 1 );
         fprintf( yyc, "dynamic %s = hbva.Length > %d ? hbva[%d] : null;\n",
                  pSlot->szName, k, k );
         pSlot = pSlot->pNext;
         k++;
      }
   }
   if( pFunc->value.asFunc.pBody )
      {
         s_pDroppedReturn = hb_csDroppedFinalReturn( pFunc->value.asFunc.pBody );
         hb_csDaAnalyse( pFunc->value.asFunc.pBody );
         hb_csScopeAnalyse( pFunc->value.asFunc.pBody );
         hb_csEmitBlock( pFunc->value.asFunc.pBody, yyc, iIndent + 1 );
         s_pDroppedReturn = NULL;
         s_da.fActive = HB_FALSE;
         s_sc.fActive = HB_FALSE;
      }
   hb_csEmitIndent( yyc, iIndent );
   fprintf( yyc, "}\n" );

   /* If the canonical signature has any ref param, emit a short
      overload that takes only the prefix of params preceding the
      first ref, all defaulted to null. The Harbour idiom is
      `FUNCTION Foo(a, @b) hb_default(@b, 0)` (the `@` on b marks it
      by-ref) where most callers pass Foo(a) -- leaving b NIL
      inside the callee -- and only a few pass Foo(a, @b). In C#,
      ref params are required; the short overload lets the
      majority of sites compile by supplying dummy storage for the
      tail and forwarding to the canonical. When the first ref is
      param 0 the prefix is empty and the short overload is
      parameterless -- exactly the `GetQty()` idiom. No-`@` callers
      with arity between iFirstRef and wParamCount still fail (they
      would need an even shorter overload per arity, skipped here
      to avoid method-bloat). Main and spread-receivers don't
      participate.

      Emitted only when the reftab recorded a call that stops before
      the first ref — the call hb_csEmitCallArgs binds to it — so no
      routine gets a short overload nothing calls
      (hb_csShortOverloadFirstRef has the rule and its history). */
   if( ! fIsMain )
   {
      char szFnKeyBuf[ 256 ];
      const char * szFnName = hb_csFuncRefKey( pFunc->value.asFunc.szName,
                                               szFnKeyBuf, sizeof( szFnKeyBuf ) );
      int iFirstRef = hb_csShortOverloadFirstRef( szFnName );
      int iMax = ( int ) pCompFunc->wParamCount;
      int k;
      if( iFirstRef >= 0 )
      {
         char szMangledBuf[ 256 ];
         /* The emitted name mangles the bare name; szFnName may be the
            <FileBase>::<Name> reftab key, which must not reach here. */
         const char * szEmitName =
            hb_csMangleStaticFunc( pFunc->value.asFunc.szName,
                                   szMangledBuf, sizeof( szMangledBuf ) );
         PHB_HVAR pP;

         fprintf( yyc, "\n" );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "public static " );
         /* The same return type as the canonical: the short overload
            answers the canonical's result unchanged, so a short call
            is as typed as a full one. Declared `dynamic`, every call
            that left the by-reference arguments out lost its type
            (easipos: 115 routines, each a RET-DYNAMIC audit row). */
         fprintf( yyc, "%s",
                  pFunc->value.asFunc.fProcedure ? "void"
                  : szRetType ? hb_csTypeMap( szRetType ) : "dynamic" );
         fprintf( yyc, " %s%s(", szEmitName,
                  hb_csTypeParamList( pFunc, ( int ) pCompFunc->wParamCount ) );
         pP = pFunc->value.asFunc.pParams;
         for( k = 0; pP && k < iFirstRef; k++ )
         {
            /* Match the canonical signature's typing per slot:
               reftab's refined type first, then Hungarian inference,
               then dynamic fallback. Using `dynamic %s = null` here
               (the original emission) collapsed every typed slot back
               to dynamic, surprising readers of the generated code
               and hiding type mismatches the canonical would have
               caught. */
            const HB_REFPARAM * pRefSlot =
               hb_refTabParam( s_pRefTab, szFnName, k );
            const char * szSlotType = NULL;
            const char * szCsType;
            if( pRefSlot && pRefSlot->szType &&
                hb_stricmp( pRefSlot->szType, "USUAL" ) != 0 )
               szSlotType = pRefSlot->szType;
            if( ! szSlotType )
               szSlotType = hb_astInferType( pP->szName, NULL );
            szCsType = hb_csTypeMap( szSlotType );
            if( k > 0 )
               fprintf( yyc, ", " );
            {
               /* Same nullability as the canonical slot: a nilable or
                  boundary-defaulted slot must arrive as null, not as the
                  value-type zero, or the callee's default never fires. */
               PHB_EXPR pDef = hb_csLiftedParamDefault(
                  pFunc, szFnName, k, pP->szName );
               HB_BOOL fNullable =
                  hb_refTabIsNilable( s_pRefTab, szFnName, k ) ||
                  ( ! pDef && hb_csBoundaryParamDefault(
                       pFunc, szFnName, k, pP->szName ) != NULL );
               fprintf( yyc, "%s%s %s = ", szCsType, fNullable ? "?" : "",
                        pP->szName );
               if( pDef )
                  hb_csEmitExpr( pDef, yyc, HB_FALSE );
               else
                  fprintf( yyc, fNullable ? "null" : "default" );
            }
            pP = pP->pNext;
         }
         fprintf( yyc, ")\n" );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "{\n" );
         /* Dummy locals for every slot the short overload elides.
            Typed to match the canonical signature so `ref _argK`
            binds — C# `ref` is invariant, a `ref dynamic` cell
            won't satisfy a `ref bool` parameter. Same slot-type
            lookup the canonical-emit loop used. */
         {
            PHB_HVAR pQ = pFunc->value.asFunc.pParams;
            int j;
            for( j = 0; pQ && j < iFirstRef; j++ )
               pQ = pQ->pNext;
            for( k = iFirstRef; k < iMax; k++ )
            {
               const HB_REFPARAM * pSlot =
                  hb_refTabParam( s_pRefTab, szFnName, k );
               const char * szSlotType = NULL;
               if( pSlot && pSlot->szType &&
                   hb_stricmp( pSlot->szType, "USUAL" ) != 0 )
                  szSlotType = pSlot->szType;
               if( ! szSlotType && pQ )
                  szSlotType = hb_astInferType( pQ->szName, NULL );
               hb_csEmitIndent( yyc, iIndent + 1 );
               {
                  /* Forward a lifted default too — the canonical's own
                     `= <const>` never applies to an explicit argument —
                     and pass null, not the value-type zero, into a
                     nilable or boundary-defaulted slot. */
                  PHB_EXPR pDef = pQ ? hb_csLiftedParamDefault(
                     pFunc, szFnName, k, pQ->szName ) : NULL;
                  HB_BOOL fNullable =
                     hb_refTabIsNilable( s_pRefTab, szFnName, k ) ||
                     ( ! pDef && pQ && hb_csBoundaryParamDefault(
                          pFunc, szFnName, k, pQ->szName ) != NULL );
                  const char * szCsSlot = hb_csTypeMap( szSlotType );
                  fprintf( yyc, "%s%s _arg%d = ", szCsSlot,
                           fNullable ? "?" : "", k );
                  if( pDef )
                     hb_csEmitExpr( pDef, yyc, HB_FALSE );
                  else
                     fprintf( yyc, "%s", fNullable ? "null" : hb_csDefaultValue( szCsSlot ) );
               }
               fprintf( yyc, ";\n" );
               if( pQ )
                  pQ = pQ->pNext;
            }
         }
         hb_csEmitIndent( yyc, iIndent + 1 );
         if( ! pFunc->value.asFunc.fProcedure )
            fprintf( yyc, "return " );
         fprintf( yyc, "%s(", szEmitName );
         pP = pFunc->value.asFunc.pParams;
         for( k = 0; pP && k < iFirstRef; k++ )
         {
            if( k > 0 )
               fprintf( yyc, ", " );
            fprintf( yyc, "%s", pP->szName );
            pP = pP->pNext;
         }
         for( k = iFirstRef; k < iMax; k++ )
         {
            if( k > 0 )
               fprintf( yyc, ", " );
            if( hb_csParamEmitsRef( szFnName, k ) )
               fprintf( yyc, "ref _arg%d", k );
            else
               fprintf( yyc, "_arg%d", k );
         }
         fprintf( yyc, ");\n" );
         hb_csEmitIndent( yyc, iIndent );
         fprintf( yyc, "}\n" );
      }
   }

   s_szCurrentFunc[ 0 ] = '\0';
   s_pCurrentFuncNode = NULL;
   s_fCurrentSpread = HB_FALSE;
}

/* ---- Main entry point ---- */

void hb_compGenCSharp( HB_COMP_DECL, PHB_FNAME pFileName )
{
   char szFileName[ HB_PATH_MAX ];
   PHB_AST_NODE pFunc;
   FILE * yyc;
   HB_CS_CLASS * pClassList = NULL;
   HB_CS_CLASS * pClassLast = NULL;
   HB_BOOL fHasStandalone = HB_FALSE;

   /* Expose pComp to deeply-nested static emitters so they can call
      hb_compGenError without each receiving HB_COMP_DECL explicitly. */
   s_pCompCtx = HB_COMP_PARAM;

   /* Build output filename with .cs extension, and capture the base
      name (without path or extension) for use as a STATIC-var name
      prefix. See hb_csIsFileStatic for the collision rationale. */
   hb_csResetFileStatics();
   /* The head of ast.pFuncList is the file-decl container (includes,
      classes, file-level STATICs live in its body). STATICs found
      there are file-scope; STATICs in any later function are private
      to that function. */
   s_pFileDeclFunc = HB_COMP_PARAM->ast.pFuncList;
   {
      PHB_FNAME pOut = hb_fsFNameSplit( HB_COMP_PARAM->szFile );
      pFileName->szExtension = ".cs";
      if( HB_COMP_PARAM->pOutPath && HB_COMP_PARAM->pOutPath->szPath )
         pFileName->szPath = HB_COMP_PARAM->pOutPath->szPath;
      else if( pOut->szPath )
         pFileName->szPath = pOut->szPath;
      hb_fsFNameMerge( szFileName, pFileName );
      if( pOut->szName )
      {
         /* Project may override with a curated CamelCase via
            --filename-casing. Falls back to the on-disk stem casing. */
         const char * szCanon = hb_fileCaseLookup( pOut->szName );
         hb_strncpy( s_szFileBase,
                     szCanon ? szCanon : pOut->szName,
                     sizeof( s_szFileBase ) - 1 );
      }
      /* Hand the current file's full basename (stem + original
         extension) to the defines map so per-file local rows can
         shadow the globals during lookup. */
      if( pOut->szName )
      {
         char szBasename[ HB_PATH_MAX ];
         hb_snprintf( szBasename, sizeof( szBasename ), "%s%s",
                      pOut->szName,
                      pOut->szExtension ? pOut->szExtension : ".prg" );
         hb_defineMapSetCurrentFile( szBasename );
      }
      else
         hb_defineMapSetCurrentFile( NULL );
      hb_xfree( pOut );
   }

   yyc = hb_fopen( szFileName, "w" );
   if( ! yyc )
   {
      hb_compGenError( HB_COMP_PARAM, hb_comp_szErrors, 'E',
                       HB_COMP_ERR_CREATE_OUTPUT, szFileName, NULL );
      return;
   }
   hb_snprintf( s_szScratch, sizeof( s_szScratch ), "%s.tmp", szFileName );

   s_iLastLine = 0;

   /* Build the user-function signature table. We first merge in any
      pre-scanned table from disk (the result of `hbtranspiler -GF`
      run over the whole codebase) so that cross-file call-site
      information is visible. Then we scan this file's own AST to
      pick up anything new, and any stale-on-disk entries for
      functions defined in this file get overwritten. */
   s_pRefTab = hb_refTabNew();
   hb_refTabLoad( s_pRefTab, hb_refTabGetPath() );
   /* the runtime's own classes (hbclasses.tab) and the .NET classes the
      program reaches (--extern=) */
   hb_refTabLoadBuiltinClasses( s_pRefTab );
   if( hb_refTabGetExternPath() )
      hb_refTabLoadExtern( s_pRefTab, hb_refTabGetExternPath() );
   hb_refTabCollect( s_pRefTab, HB_COMP_PARAM );
   hb_refTabDemoteBlockSigs( s_pRefTab );

   /* Publish the reftab to hb_astInferFromPrefix so `o<ClassName>` /
      `so<ClassName>` variable names resolve to the specific class
      during emit too — nested hb_astPropagate calls save/restore
      around this, so the reftab stays live for the whole pass. */
   hb_astSetPrefixReftab( s_pRefTab );
   /* the file's STATIC functions, for a bare-name call's return type */
   hb_astSetFileFuncs( HB_COMP_PARAM->ast.pFuncList );

   /* Collect STATIC function/procedure names so intra-file call sites
      can be mangled consistently with the declaration. Cross-file
      callers can't reach these (that's the language rule) so we don't
      need to track them in hbreftab. */
   {
      PHB_AST_NODE pF = HB_COMP_PARAM->ast.pFuncList;
      while( pF )
      {
         if( pF->type == HB_AST_FUNCTION &&
             pF->value.asFunc.szName &&
             ( pF->value.asFunc.cScope & HB_FS_STATIC ) != 0 )
            hb_csAddFileStaticFunc( pF->value.asFunc.szName );
         pF = pF->pNext;
      }
   }

   /* Collect CLASS nodes from startup function */
   s_pClassList = NULL;
   {
      PHB_AST_NODE pFirst = HB_COMP_PARAM->ast.pFuncList;
      if( pFirst && pFirst->type == HB_AST_FUNCTION &&
          pFirst->value.asFunc.pBody &&
          pFirst->value.asFunc.pBody->type == HB_AST_BLOCK )
      {
         PHB_AST_NODE pStmt = pFirst->value.asFunc.pBody->value.asBlock.pFirst;
         s_pClassList = pStmt;
         hb_astSetFileDecls( pStmt );   /* its #defines: constant subscripts */
         while( pStmt )
         {
            if( pStmt->type == HB_AST_CLASS )
            {
               HB_CS_CLASS * pClass = ( HB_CS_CLASS * ) hb_xgrab( sizeof( HB_CS_CLASS ) );
               pClass->szName = pStmt->value.asClass.szName;
               pClass->pClassNode = pStmt;
               pClass->pMethods = NULL;
               pClass->pMethodsLast = NULL;
               pClass->fDynamic = HB_FALSE;
               pClass->pNext = NULL;
               if( pClassLast )
               {
                  pClassLast->pNext = pClass;
                  pClassLast = pClass;
               }
               else
                  pClassList = pClassLast = pClass;
            }
            pStmt = pStmt->pNext;
         }
      }
   }

   /* Walk function list and collect methods into their classes */
   {
      PHB_HFUNC pCompFunc = HB_COMP_PARAM->functions.pFirst;
      pFunc = HB_COMP_PARAM->ast.pFuncList;
      while( pFunc )
      {
         if( pFunc->type == HB_AST_FUNCTION )
         {
            while( pCompFunc && ( pCompFunc->funFlags & HB_FUNF_FILE_DECL ) )
               pCompFunc = pCompFunc->pNext;

            if( pCompFunc && ! ( pCompFunc->funFlags & HB_FUNF_FILE_FIRST ) )
            {
               /* Check if this is a method implementation */
               PHB_AST_NODE pFirstStmt = NULL;
               const char * szClassName = NULL;

               if( pFunc->value.asFunc.pBody &&
                   pFunc->value.asFunc.pBody->type == HB_AST_BLOCK )
                  pFirstStmt = pFunc->value.asFunc.pBody->value.asBlock.pFirst;

               if( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD &&
                   pFirstStmt->value.asClassMethod.szClass )
                  szClassName = pFirstStmt->value.asClassMethod.szClass;

               if( szClassName )
               {
                  HB_CS_CLASS * pClass = hb_csFindClass( pClassList, szClassName );
                  if( pClass )
                  {
                     hb_csAddMethod( pClass, pFunc, pCompFunc );
                     if( ! pClass->fDynamic &&
                         pFunc->value.asFunc.pBody &&
                         hb_csBlockHasMacroSend( pFunc->value.asFunc.pBody ) )
                        pClass->fDynamic = HB_TRUE;
                  }
               }
               else if( pFunc->value.asFunc.pBody &&
                        pFunc->value.asFunc.pBody->value.asBlock.pFirst )
                  fHasStandalone = HB_TRUE;
            }
            if( pCompFunc )
               pCompFunc = pCompFunc->pNext;
         }
         pFunc = pFunc->pNext;
      }
   }

   /* ---- Emit C# output ---- */

   /* No using lines: the program's project imports what every file needs
      (EasiPOS's host/GlobalUsings.cs) — System's namespaces, HbRuntime,
      whose functions the calls name bare, and Program, so a method of any
      class calls the program's own functions bare. */

   /* The comments at file scope, from the startup function */
   {
      PHB_AST_NODE pFirst = HB_COMP_PARAM->ast.pFuncList;
      if( pFirst && pFirst->type == HB_AST_FUNCTION &&
          pFirst->value.asFunc.pBody &&
          pFirst->value.asFunc.pBody->type == HB_AST_BLOCK )
      {
         PHB_AST_NODE pStmt = pFirst->value.asFunc.pBody->value.asBlock.pFirst;
         while( pStmt )
         {
            if( pStmt->type == HB_AST_COMMENT )
               hb_csEmitNode( pStmt, yyc, 0 );
            pStmt = pStmt->pNext;
         }
      }
   }

   /* Pre-pass: register every file-scope STATIC name into the
      csFileStatic table *before* any class method body emits. The
      main walker (below — the one that also emits the
      `static dynamic <file>_<name>` class fields) runs AFTER the
      classes are emitted, so method-local statics weren't in the
      registry yet when their body references were walked by
      HB_ET_VARIABLE. Body refs then fell through to the bare-name
      branch while the field declaration ultimately emitted with the
      `<file>_<name>` mangling, and the two stopped matching.
      MEMVAR intentionally stays out of this pre-pass: the main
      walker's MEMVAR field-emit is guarded by
      `! hb_csIsFileMemvar(name)` as its dedup check, so a pre-pass
      registration would make the main walker think the field was
      already declared and skip it (test16 exercises this). MEMVAR
      body-ref ordering isn't affected because MEMVARs are captured
      at the function-body's MEMVAR directive, not at method-local
      statics. */
   {
      PHB_AST_NODE pF = HB_COMP_PARAM->ast.pFuncList;
      while( pF )
      {
         if( pF->type == HB_AST_FUNCTION && pF->value.asFunc.pBody &&
             pF->value.asFunc.pBody->type == HB_AST_BLOCK )
         {
            PHB_AST_NODE pStmt = pF->value.asFunc.pBody->value.asBlock.pFirst;
            /* STATICs in the file-decl head are file-scope (owner
               NULL); those inside a real function body are private to
               that function per Harbour's rule. */
            const char * szOwner = ( pF == s_pFileDeclFunc )
               ? NULL : pF->value.asFunc.szName;
            s_szStaticScope = szOwner;
            while( pStmt )
            {
               if( pStmt->type == HB_AST_STATIC )
               {
                  hb_csAddFileStatic( pStmt->value.asVar.szName, szOwner );
                  /* Seed hash-family statics with their declaration-
                     derived type so the key-type pre-pass below has a
                     starting point to upgrade. Other types keep the
                     lazy set-at-field-emit behavior. */
                  {
                     const char * szT = hb_astInferType(
                        pStmt->value.asVar.szName,
                        pStmt->value.asVar.pInit );
                     /* a declared static (`STATIC s_a AS ARRAY OF CLASS
                        X`) is its declaration's type from the start, so a
                        function reading it sees the element type */
                     if( pStmt->value.asVar.szDeclType )
                        hb_csSetFileStaticType( pStmt->value.asVar.szName,
                           hb_astDeclCanon( s_pRefTab, pStmt->value.asVar.szDeclType ) );
                     else if( hb_astIsHashFamily( szT ) ||
                         ( szT && hb_stricmp( szT, "INTEGER" ) == 0 ) )
                        hb_csSetFileStaticType(
                           pStmt->value.asVar.szName, szT );
                  }
               }
               pStmt = pStmt->pNext;
            }
         }
         pF = pF->pNext;
      }
      s_szStaticScope = NULL;
   }

   /* Hash key-type pre-pass: observe subscripts on hash statics and
      factory-assignment shapes to a fixed point, before anything
      emits. See the block comment at hb_csHashScanExpr. */
   s_iRetKeyOvr = 0;
   {
      HB_BOOL fChg;
      do
      {
         PHB_AST_NODE pF = HB_COMP_PARAM->ast.pFuncList;
         fChg = HB_FALSE;
         while( pF )
         {
            if( pF->type == HB_AST_FUNCTION )
            {
               s_szStaticScope = ( pF == s_pFileDeclFunc )
                  ? NULL : pF->value.asFunc.szName;
               hb_csHashScanBlock( pF->value.asFunc.pBody, &fChg );
            }
            pF = pF->pNext;
         }
      }
      while( fChg );
      s_szStaticScope = NULL;
   }

   /* Integer demotion pre-pass: a file STATIC seeded from an integer
      define is `long`; a hard disqualifier written into it from ANY
      function of the file — a division, a `^`, a fractional literal,
      `/=`, `^=` — makes it `decimal` (kpprt's `snKPPluLen := KPLINELEN
      / 2`). A soft write leaves it `long` and the assignment coerces.
      Mirrors Pass 2.5's hard rule for locals, which only sees the
      body a variable is declared in. */
   {
      PHB_AST_NODE pF = HB_COMP_PARAM->ast.pFuncList;
      while( pF )
      {
         if( pF->type == HB_AST_FUNCTION )
         {
            s_szStaticScope = ( pF == s_pFileDeclFunc )
               ? NULL : pF->value.asFunc.szName;
            hb_csIntDemoteBlock( pF->value.asFunc.pBody );
         }
         pF = pF->pNext;
      }
      s_szStaticScope = NULL;
   }

   /* `#pragma BEGINCSHARP` blocks — raw C# the .prg carries for what
      no translation can reach, under `#ifdef __HB_TRANSPILER__` so
      Harbour never sees it. Emitted verbatim at namespace level,
      before the classes (which are all `partial`, so a block may add
      members to one), in source order. Leading whitespace is kept as
      written: the block is the author's C#. */
   hb_csEmitCSharpBlocks( yyc );

   /* Emit class definitions with their methods */
   {
      HB_CS_CLASS * pClass = pClassList;
      while( pClass )
      {
         hb_csEmitClass( pClass, yyc );
         fprintf( yyc, "\n" );
         pClass = pClass->pNext;
      }
   }

   /* Force the Program partial to open when there are file-scope
      statics to declare, even if every function in the file is a
      class method (fHasStandalone would otherwise stay false and
      the partial block — which is where the
      `static <type> <file>_<name>` field declarations go — never
      opens). Happens in library files like ccio.prg where every
      function is `METHOD ... CLASS ...` and a `static aErrs := {...}`
      inside a method still needs a class-level field to hold it.
      Harmless when no file-statics exist — the pre-pass leaves
      s_iFileStaticCount at 0 and this short-circuits. */
   if( s_iFileStaticCount > 0 )
      fHasStandalone = HB_TRUE;

   /* Emit standalone functions in a static class */
   if( fHasStandalone )
   {
      PHB_HFUNC pCompFunc = HB_COMP_PARAM->functions.pFirst;

      /* Marked `partial` so multi-file projects (e.g. test19a + test19b)
         can have their separate Program definitions merged into one
         class at the C# build step. Single-file projects are unaffected. */
      fprintf( yyc, "public static partial class Program\n{\n" );
      s_iLastLine = 0;

      /* Emit #define constants as static const members */
      {
         PHB_AST_NODE pFirst = HB_COMP_PARAM->ast.pFuncList;
         if( pFirst && pFirst->type == HB_AST_FUNCTION &&
             pFirst->value.asFunc.pBody &&
             pFirst->value.asFunc.pBody->type == HB_AST_BLOCK )
         {
            PHB_AST_NODE pStmt = pFirst->value.asFunc.pBody->value.asBlock.pFirst;
            while( pStmt )
            {
               if( pStmt->type == HB_AST_PPDEFINE )
                  hb_csEmitNode( pStmt, yyc, 1 );
               pStmt = pStmt->pNext;
            }
         }
      }

      /* Emit STATIC declarations as static class fields. Names are
         mangled with the file base name so two files declaring the
         same STATIC don't collide under the merged `partial class
         Program`. References to these names in function bodies are
         rewritten identically — see hb_csEmitExpr for HB_ET_VARIABLE. */
      {
         PHB_AST_NODE pF = HB_COMP_PARAM->ast.pFuncList;
         while( pF )
         {
            if( pF->type == HB_AST_FUNCTION && pF->value.asFunc.pBody &&
                pF->value.asFunc.pBody->type == HB_AST_BLOCK )
            {
               PHB_AST_NODE pStmt = pF->value.asFunc.pBody->value.asBlock.pFirst;
               const char * szOwner = ( pF == s_pFileDeclFunc )
                  ? NULL : pF->value.asFunc.szName;
               s_szStaticScope = szOwner;
               while( pStmt )
               {
                  if( pStmt->type == HB_AST_STATIC )
                  {
                     char szFld[ 256 ];
                     /* `STATIC s_o AS CLASS X`: the declaration's type */
                     const char * szType = pStmt->value.asVar.szDeclType ?
                        hb_astDeclCanon( s_pRefTab, pStmt->value.asVar.szDeclType ) :
                        pStmt->value.asVar.szAlias ?
                        pStmt->value.asVar.szAlias :
                        hb_astInferType( pStmt->value.asVar.szName,
                                          pStmt->value.asVar.pInit );
                     HB_BOOL fArrayDim = pStmt->value.asVar.fArrayDim &&
                        pStmt->value.asVar.pInit &&
                        ( pStmt->value.asVar.pInit->ExprType == HB_ET_ARGLIST ||
                          pStmt->value.asVar.pInit->ExprType == HB_ET_LIST );
                     hb_csAddFileStatic( pStmt->value.asVar.szName, szOwner );
                     hb_csStaticFieldName(
                        hb_csFileStaticIdx( pStmt->value.asVar.szName ),
                        szFld, sizeof( szFld ) );
                     hb_csEmitIndent( yyc, 1 );
                     if( pStmt->value.asVar.fThread )
                     {
                        /* THREAD STATIC: one per thread. C# runs a
                           [ThreadStatic] field's initializer on the first
                           thread only — any other starts with the type's
                           default — so an initializer that is not NIL, 0
                           or .F. would differ from Harbour: W0034. */
                        PHB_EXPR pInit = pStmt->value.asVar.pInit;
                        HB_BOOL fDefault = ! pInit ||
                           pInit->ExprType == HB_ET_NIL ||
                           ( pInit->ExprType == HB_ET_LOGICAL && ! pInit->value.asLogical ) ||
                           ( pInit->ExprType == HB_ET_NUMERIC &&
                             ( pInit->value.asNum.NumType == HB_ET_LONG
                                  ? pInit->value.asNum.val.l == 0
                                  : pInit->value.asNum.val.d == 0.0 ) );
                        fprintf( yyc, "[ThreadStatic] " );
                        if( ( ! fDefault || fArrayDim ) && s_pCompCtx )
                           fprintf( stderr,
                                    "hbtranspiler: %s(%d): warning W0034  "
                                    "THREAD STATIC '%s' is initialised: a thread other than "
                                    "the first would start with the C# default\n",
                                    s_pCompCtx->currModule
                                       ? hb_strCollapsePath( s_pCompCtx->currModule ) : "?",
                                    pStmt->iLine, pStmt->value.asVar.szName );
                     }
                     if( fArrayDim )
                     {
                        /* `STATIC name[dim1][dim2]...` — every
                           dimension, as Harbour allocates it, by
                           HbRuntime.Array(). szType from Hungarian is
                           usually "ARRAY"; force `List<dynamic>` so the
                           field type matches whatever the prefix says.
                           `public static` (not just `static`) so
                           methods of sibling classes in the same file
                           — which are emitted outside the Program
                           partial — can qualify as `Program.<field>`.
                           Harbour STATIC is file-scope private, but
                           since the transpiler's file-base mangling
                           already makes the name unique across the
                           whole project, widening to `public` only
                           affects IDE-level lookup and costs nothing
                           at runtime. */
                        PHB_EXPR pDim =
                           pStmt->value.asVar.pInit->value.asList.pExprList;
                        fprintf( yyc, "public static List<dynamic> %s = ", szFld );
                        hb_csEmitArrayNew( pDim, yyc );
                        fprintf( yyc, ";\n" );
                     }
                     else
                     {
                        /* Strict-typed emit: do NOT silently rewrite
                           NIL inits to `default` for value types. A
                           Hungarian-typed value-type STATIC initialised
                           to NIL produces `decimal x = null` which C#
                           rejects (CS0037). Each such site is a source
                           bug to be cleaned up — pick a real default
                           (`:= 0`, `:= .F.`) or drop the init. */
                        /* The hash key-type pre-pass may have upgraded
                           this static's registry entry (HASH → HASHN /
                           HASHC) from subscript usage inside function
                           bodies — that evidence outranks the weak
                           declaration-derived HASH. */
                        {
                           const char * szReg = hb_csFileStaticType(
                              pStmt->value.asVar.szName );
                           if( szReg && szType &&
                               hb_stricmp( szType, "HASH" ) == 0 &&
                               hb_astIsHashFamily( szReg ) &&
                               hb_stricmp( szReg, "HASH" ) != 0 )
                              szType = szReg;
                           /* ... and the integer pre-pass may have
                              demoted an INTEGER static to NUMERIC on a
                              hard disqualifier in some function body. */
                           if( szReg && szType &&
                               hb_stricmp( szType, "INTEGER" ) == 0 &&
                               hb_stricmp( szReg, "NUMERIC" ) == 0 )
                              szType = szReg;
                        }
                        hb_csSetFileStaticType(
                           pStmt->value.asVar.szName, szType );
                        fprintf( yyc, "public static %s %s",
                                 hb_csTypeMap( szType ), szFld );
                        if( pStmt->value.asVar.pInit )
                        {
                           const char * szSavedKey = s_szHashKeyCs;
                           fprintf( yyc, " = " );
                           /* The field is indented 4 spaces (class body
                              level 1); a hash or array literal laid out
                              over several lines puts its elements one
                              level deeper, at 8. Cleared after, so nothing
                              else is laid out from this column. */
                           s_iExprIndent = 8;
                           s_szHashKeyCs = hb_csHashKeyCsFor( szType );
                           hb_csExpectLiteral( szType, pStmt->value.asVar.pInit );
                           hb_csEmitExpr( pStmt->value.asVar.pInit, yyc, HB_FALSE );
                           s_szHashKeyCs = szSavedKey;
                           s_iExprIndent = 0;
                        }
                        fprintf( yyc, ";\n" );
                     }
                  }
                  else if( pStmt->type == HB_AST_MEMVAR )
                  {
                     /* File-scope MEMVAR: emit a shared `dynamic` field
                        under the partial class. Mangled with file base
                        to avoid CS0102 when another .prg also MEMVARs
                        the same name. Skipped when the name is a
                        registered PUBLIC — the PUBLIC owner emits a
                        bare `public static dynamic <name>;` field and
                        every file's references bind to that instead
                        (see HB_ET_VARIABLE emission). Mangled MEMVAR
                        fields shadowed by PUBLICs would leave half the
                        references undefined. */
                     const char * szMName = pStmt->value.asVar.szName;
                     if( ! hb_csIsFileMemvar( szMName ) &&
                         ! ( s_pRefTab && hb_refTabIsPublic( s_pRefTab, szMName ) ) )
                     {
                        hb_csAddFileMemvar( szMName );
                        hb_csEmitIndent( yyc, 1 );
                        /* `public static` so sibling-class methods
                           can qualify as `Program.<field>`; see the
                           STATIC emit above for rationale. */
                        fprintf( yyc, "public static dynamic %s_%s;\n",
                                 s_szFileBase, szMName );
                     }
                  }
                  else
                     /* A PUBLIC, here or inside an IF, a loop, a CASE or a
                        SEQUENCE of the routine: the owning file declares
                        its field (hb_csEmitPublicFields). */
                     hb_csEmitPublicFields( pStmt, yyc );
                  pStmt = pStmt->pNext;
               }
            }
            pF = pF->pNext;
         }
         s_szStaticScope = NULL;
      }

      pFunc = HB_COMP_PARAM->ast.pFuncList;
      while( pFunc )
      {
         if( pFunc->type == HB_AST_FUNCTION )
         {
            while( pCompFunc && ( pCompFunc->funFlags & HB_FUNF_FILE_DECL ) )
               pCompFunc = pCompFunc->pNext;

            if( pCompFunc && ! ( pCompFunc->funFlags & HB_FUNF_FILE_FIRST ) )
            {
               /* Check if NOT a method */
               PHB_AST_NODE pFirstStmt = NULL;
               if( pFunc->value.asFunc.pBody &&
                   pFunc->value.asFunc.pBody->type == HB_AST_BLOCK )
                  pFirstStmt = pFunc->value.asFunc.pBody->value.asBlock.pFirst;

               if( ! ( pFirstStmt && pFirstStmt->type == HB_AST_CLASSMETHOD &&
                       pFirstStmt->value.asClassMethod.szClass ) )
               {
                  if( pFunc->value.asFunc.pBody &&
                      pFunc->value.asFunc.pBody->value.asBlock.pFirst )
                  {
                     hb_csEmitFunc( pFunc, pCompFunc, yyc, 1 );
                  }
               }
            }
            if( pCompFunc )
               pCompFunc = pCompFunc->pNext;
         }
         pFunc = pFunc->pNext;
      }

      fprintf( yyc, "}\n" );
   }

   /* Cleanup */
   hb_astSetPrefixReftab( NULL );
   hb_astSetFileFuncs( NULL );
   hb_csFreeClasses( pClassList );
   hb_refTabFree( s_pRefTab );
   s_pRefTab = NULL;
   hb_csResetFileStatics();
   fclose( yyc );
   hb_csScratchClose();

   if( ! HB_COMP_PARAM->fQuiet )
   {
      char buffer[ HB_PATH_MAX + 64 ];
      hb_snprintf( buffer, sizeof( buffer ),
                   "Generating C# output to '%s'... Done.\n", szFileName );
      hb_compOutStd( HB_COMP_PARAM, buffer );
   }
}
