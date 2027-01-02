/*
** Stored procedures and stored functions for SQLite.
**
** This file is NOT part of upstream SQLite.  It implements an SQL/PSM style
** procedural language (close to the MySQL dialect):
**
**     CREATE PROCEDURE name(IN a INT, OUT b TEXT, ...) BEGIN ... END;
**     CREATE FUNCTION name(a INT) RETURNS INT BEGIN ... RETURN x; END;
**     CALL name(1, ...);
**     NEXT RESULT;
**     DROP PROCEDURE name;   DROP FUNCTION name;
**
** DESIGN
**
**   (1) Routine source text lives in an ordinary table named sys_routines.
**       Stock SQLite can therefore still open, read and write the file.
**
**   (2) A hand-written recursive-descent parser turns the source text into a
**       tree of ProcStmt objects.  Embedded SQL and expressions are kept as
**       text (ProcSql objects).  They are compiled the first time that they
**       run and the prepared statements are cached.  Compilation has to be
**       lazy because a routine may use TEMP tables that it creates itself.
**
**   (3) While an embedded statement is being compiled, Parse.pProcBind points
**       to a ProcBind object.  The name resolver (resolve.c) calls
**       sqlite3ProcResolveVar() for a name that matches no column, and the
**       reference becomes a bound parameter.
**
**   (4) A CALL runs to completion inside of the OP_ProcExec opcode.  Result
**       sets are spooled (to memory, then to a temp file) and are returned
**       by OP_ProcRow afterwards.  All changes of one CALL are atomic.
**
**   (5) Stored functions may be used in any query.  They are read-only.
*/
#include "sqliteInt.h"
#include "vdbeInt.h"

/* Name of the table that holds the routines */
#define PROC_TABLE "sys_routines"

/* Maximum depth of nested CALLs, and of nested statements in source text */
#ifndef SQLITE_MAX_PROC_DEPTH
# define SQLITE_MAX_PROC_DEPTH 100
#endif
#define PROC_MAX_NEST 60

/* Move a result set to a temp file once it is larger than this */
#ifndef SQLITE_PROC_SPILL
# define SQLITE_PROC_SPILL 1048576
#endif

typedef struct ProcSql ProcSql;
typedef struct ProcVar ProcVar;
typedef struct ProcScope ProcScope;
typedef struct ProcCurDef ProcCurDef;
typedef struct ProcHandler ProcHandler;
typedef struct ProcCondVal ProcCondVal;
typedef struct ProcArg ProcArg;
typedef struct ProcStmt ProcStmt;
typedef struct ProcRoutine ProcRoutine;
typedef struct ProcName ProcName;
typedef struct ProcMemBlk ProcMemBlk;
typedef struct ProcSpool ProcSpool;
typedef struct ProcRef ProcRef;
typedef struct ProcCache ProcCache;
typedef struct ProcInst ProcInst;
typedef struct ProcCond ProcCond;
typedef struct ProcBlock ProcBlock;
typedef struct ProcSavept ProcSavept;
typedef struct ProcFrame ProcFrame;
typedef struct ProcRun ProcRun;
typedef struct ProcLookup ProcLookup;
typedef struct ProcParser ProcParser;
typedef struct ProcFuncRef ProcFuncRef;

/* One embedded SQL statement or expression */
struct ProcSql {
  char *z;                /* SQL text */
  int iLine;              /* Line number within the routine */
  int iSql;               /* Index into ProcInst.aCache[] */
  ProcScope *pScope;      /* Innermost scope at this point */
  ProcSql *pNext;         /* Next in ProcRoutine.pSqlList */
};

/* A variable or parameter */
struct ProcVar {
  char *zName;
  char aff;               /* Affinity from the declared type */
  u8 eMode;               /* PMODE_* for parameters */
  int iSlot;              /* Index into ProcInst.apVar[] */
  ProcSql *pDflt;         /* DEFAULT expression or NULL */
  ProcVar *pNext;
};
#define PMODE_IN     1
#define PMODE_OUT    2
#define PMODE_INOUT  3

struct ProcCurDef {
  char *zName;
  int iCur;               /* Index into ProcInst.apCur[] */
  ProcSql *pSql;
  ProcCurDef *pNext;
};

/* A condition value of a handler, or a named condition */
struct ProcCondVal {
  u8 eType;               /* PCOND_* */
  char zState[6];         /* For PCOND_STATE */
  int iCode;              /* For PCOND_CODE */
  char *zName;            /* Name, for DECLARE ... CONDITION */
  ProcCondVal *pNext;
};
#define PCOND_STATE     1
#define PCOND_CODE      2
#define PCOND_EXCEPTION 3
#define PCOND_NOTFOUND  4
#define PCOND_WARNING   5

struct ProcHandler {
  u8 eType;               /* PHAND_* */
  ProcCondVal *pCond;     /* Conditions that are handled */
  ProcStmt *pBody;
  ProcHandler *pNext;
};
#define PHAND_CONTINUE 1
#define PHAND_EXIT     2
#define PHAND_UNDO     3

struct ProcScope {
  ProcScope *pParent;
  char *zLabel;           /* Qualifier: routine name, block label, FOR name */
  ProcVar *pVar;
  ProcCurDef *pCur;
  ProcCondVal *pCondName;
  int iFor;               /* Index into ProcInst.apFor[], or -1 */
  u8 bHandler;            /* True for the scope of a handler body */
};

struct ProcArg {          /* Argument of CALL, or target of INTO */
  ProcSql *pExpr;
  ProcVar *pVar;          /* Set if the argument is a plain variable */
  ProcArg *pNext;
};

struct ProcStmt {
  u8 op;                  /* PS_* */
  u8 bUndo;               /* PS_BLOCK: has an UNDO handler */
  u8 bDml;                /* PS_SQL: INSERT, UPDATE or DELETE */
  int iLine;
  int iLabel;             /* Label id for blocks, loops, LEAVE, ITERATE */
  ProcSql *pSql;          /* Expression or statement */
  ProcStmt *pBody;        /* Nested statements */
  ProcStmt *pElse;        /* ELSE branch, or list of WHEN branches */
  ProcVar *pVar;          /* Target of SET, or declared variable */
  ProcArg *pArg;          /* INTO targets or CALL arguments */
  ProcHandler *pHandler;  /* PS_BLOCK: handlers */
  ProcScope *pScope;      /* PS_BLOCK, PS_FOR: the scope that it opens */
  ProcCurDef *pCur;       /* OPEN, FETCH, CLOSE */
  char *zName;            /* CALL target, or savepoint name */
  char *zDb;              /* CALL schema or NULL */
  ProcCondVal *pCond;     /* SIGNAL */
  ProcStmt *pNext;
};
#define PS_BLOCK      1
#define PS_DECLARE    2
#define PS_SET        3
#define PS_IF         4
#define PS_CASE       5
#define PS_WHEN       6
#define PS_WHILE      7
#define PS_REPEAT     8
#define PS_LOOP       9
#define PS_FOR       10
#define PS_LEAVE     11
#define PS_ITERATE   12
#define PS_RETURN    13
#define PS_OPEN      14
#define PS_FETCH     15
#define PS_CLOSE     16
#define PS_CALL      17
#define PS_SIGNAL    18
#define PS_RESIGNAL  19
#define PS_SAVEPOINT 20
#define PS_RELEASE   21
#define PS_ROLLBACK  22
#define PS_SQL       23

struct ProcName { char *zName; char *zDb; ProcName *pNext; };
struct ProcMemBlk { ProcMemBlk *pNext; };

struct ProcRoutine {
  int nRef;
  u8 bFunc;               /* True for a function */
  u8 bDeterministic;
  u8 bWrites;             /* Changes a table that is not TEMP */
  u8 eAccess;             /* 0: by analysis  1: READS  2: MODIFIES */
  char affRet;            /* Affinity of the function result */
  char *zName;
  char *zDb;              /* Name of the database that it was loaded from */
  char *zKey;             /* Hash key */
  char *zSql;             /* Source text */
  ProcScope *pParam;
  int nParam;
  ProcStmt *pBody;
  ProcSql *pSqlList;
  ProcName *pCallee;      /* Procedures that are called directly */
  int nSql, nVar, nCur, nFor;
  u32 iVisit;
  ProcMemBlk *pMem;       /* All memory of the parse tree */
  ProcInst *pFree;        /* Idle instances */
};

/* A list of rows that is written once and then read sequentially */
struct ProcSpool {
  sqlite3 *db;
  int nCol;
  char **azName;
  Mem *aMem;              /* Current row */
  i64 nRow, iRow;
  u8 *aBuf;               /* Write buffer, and then read window */
  i64 nBuf, nAlloc;
  i64 iOff;               /* File offset of aBuf[0] */
  i64 iRead;              /* Next byte to read */
  i64 nTotal;
  u8 bReading;
  sqlite3_file *pFd;
  ProcSpool *pNext;
};

/* Reference from an embedded statement to a variable */
struct ProcRef {
  int iFor;               /* apFor[] index if iKind==PREF_FOR */
  int iCol;               /* Slot, or column of the FOR row */
  u8 eKind;
};
#define PREF_VAR   0
#define PREF_FOR   1
#define PREF_STATE 2
#define PREF_CODE  3
#define PREF_MSG   4

struct ProcBind {
  ProcInst *pInst;        /* Instance, or NULL when checking CREATE */
  ProcScope *pScope;
  int nRef, nAlloc;
  ProcRef *aRef;
  u8 bSyntax;             /* Set if there was a syntax error */
};

struct ProcCache {
  sqlite3_stmt *pStmt;
  ProcBind b;
};

/* State that belongs to one invocation of a routine.  Reused later on. */
struct ProcInst {
  ProcRoutine *pR;
  ProcCache *aCache;
  sqlite3_value **apVar;
  ProcSpool **apCur;
  ProcSpool **apFor;
  char **azForSig;        /* Column names that the FOR loop had last time */
  ProcFrame *pF;
  ProcInst *pNext;
};

/* An error or other condition */
struct ProcCond {
  int rc;                 /* SQLite result code */
  char zState[6];
  u8 bSignal;             /* Raised by SIGNAL */
  char *zMsg;             /* From sqlite3_malloc() */
  char *zWhere;           /* Routine and line, or NULL */
  ProcCond *pPrev;
};

struct ProcBlock {
  ProcStmt *pStmt;
  int nSp0;               /* db->nSavepoint on entry */
  int iUndo;              /* Savepoint of UNDO handlers or -1 */
  ProcBlock *pParent;
};

struct ProcSavept { char *zName; int iLevel; ProcSavept *pNext; };

struct ProcFrame {
  ProcRun *pRun;
  ProcRoutine *pR;
  ProcInst *pInst;
  ProcBlock *pBlock;      /* Active blocks, innermost first */
  ProcCond *pCond;        /* Condition being handled */
  ProcSavept *pSp;        /* Named savepoints */
  sqlite3_value *pRet;    /* RETURN value */
  int iLabel;             /* Target of FLOW_LEAVE and FLOW_ITERATE */
  int iLine;
  ProcBlock *pUnwind;     /* Target of FLOW_UNWIND */
  ProcHandler *pUnwindH;
  ProcCond sUnwind;
};

struct ProcRun {
  sqlite3 *db;
  ProcCond err;           /* Current error if err.rc!=0 */
  u8 bFatal;              /* The error cannot be handled */
  u8 bFunc;               /* Called as a function: read-only */
  int nMinSp;             /* The transaction is gone if fewer savepoints */
  int nDepth;
  ProcSpool *pFirst, *pLast;
};

struct ProcLookup { char *zDb; sqlite3_stmt *pStmt; ProcLookup *pNext; };

/* Per-connection state: sqlite3.pProc */
struct ProcDb {
  Hash hRoutine;
  ProcLookup *pLookup;
  ProcSpool *pPending;    /* Results for NEXT RESULT */
  u32 iVisit;
  int nFuncDepth;
  u8 bAuto;               /* Autocommit was on when the CALL started */
  u8 bFuncErr;            /* A stored function has just failed ... */
  u8 bFuncSignal;         /* ... because of a SIGNAL ... */
  char zFuncState[6];     /* ... with this SQLSTATE */
};

struct ProcFuncRef { int iId; char zName[1]; };

/* Control flow codes */
#define FLOW_OK      0
#define FLOW_LEAVE   1
#define FLOW_ITERATE 2
#define FLOW_RETURN  3
#define FLOW_UNWIND  4
#define FLOW_ERROR   5

static void procInvoke(sqlite3_context*,int,sqlite3_value**);
static int procExec(ProcFrame*, ProcStmt*);
static int procExecList(ProcFrame*, ProcStmt*);

/***************************************************************************
** Spool
***************************************************************************/
static void procSpoolFree(ProcSpool *p){
  int i;
  if( p==0 ) return;
  if( p->aMem ){
    for(i=0; i<p->nCol; i++) sqlite3VdbeMemRelease(&p->aMem[i]);
    sqlite3_free(p->aMem);
  }
  if( p->azName ){
    for(i=0; i<p->nCol; i++) sqlite3_free(p->azName[i]);
    sqlite3_free(p->azName);
  }
  if( p->pFd ) sqlite3OsCloseFree(p->pFd);
  sqlite3_free(p->aBuf);
  sqlite3_free(p);
}
static void procSpoolFreeList(ProcSpool *p){
  while( p ){
    ProcSpool *pNext = p->pNext;
    procSpoolFree(p);
    p = pNext;
  }
}
static ProcSpool *procSpoolNew(sqlite3 *db, int nCol){
  ProcSpool *p = sqlite3_malloc64(sizeof(*p));
  int i;
  if( p==0 ) return 0;
  memset(p, 0, sizeof(*p));
  p->db = db;
  p->azName = sqlite3_malloc64(sizeof(char*)*(i64)(nCol+1));
  p->aMem = sqlite3_malloc64(sizeof(Mem)*(i64)(nCol+1));
  if( p->azName==0 || p->aMem==0 ){
    procSpoolFree(p);
    return 0;
  }
  p->nCol = nCol;
  memset(p->azName, 0, sizeof(char*)*(i64)(nCol+1));
  for(i=0; i<nCol; i++) sqlite3VdbeMemInit(&p->aMem[i], db, MEM_Null);
  return p;
}
static int procSpoolGrow(ProcSpool *p, i64 nNeed){
  if( nNeed>p->nAlloc ){
    i64 nNew = nNeed + nNeed/2 + 256;
    u8 *aNew = sqlite3_realloc64(p->aBuf, nNew);
    if( aNew==0 ) return SQLITE_NOMEM_BKPT;
    p->aBuf = aNew;
    p->nAlloc = nNew;
  }
  return SQLITE_OK;
}
static int procSpoolFlush(ProcSpool *p){
  int rc = SQLITE_OK;
  if( p->pFd==0 ){
    rc = sqlite3OsOpenMalloc(p->db->pVfs, 0, &p->pFd,
      SQLITE_OPEN_TEMP_JOURNAL |
      SQLITE_OPEN_READWRITE    | SQLITE_OPEN_CREATE |
      SQLITE_OPEN_EXCLUSIVE    | SQLITE_OPEN_DELETEONCLOSE, &rc
    );
  }
  if( rc==SQLITE_OK ){
    i64 iDone = 0;
    while( rc==SQLITE_OK && iDone<p->nBuf ){
      int n = (int)MIN(p->nBuf-iDone, 65536);
      rc = sqlite3OsWrite(p->pFd, &p->aBuf[iDone], n, p->iOff+iDone);
      iDone += n;
    }
    p->iOff += p->nBuf;
    p->nBuf = 0;
  }
  return rc;
}
/* Add one row.  Each value is a type byte that is followed by 8 bytes for a
** number, or by an 8-byte length and the content. */
static int procSpoolAdd(ProcSpool *p, sqlite3_value **apVal){
  int i;
  int rc;
  for(i=0; i<p->nCol; i++){
    int eType = sqlite3_value_type(apVal[i]);
    const void *a = 0;
    i64 n = 0;
    u8 *pOut;
    u8 aNum[8] = {0,0,0,0,0,0,0,0};
    if( eType==SQLITE_INTEGER ){
      i64 v = sqlite3_value_int64(apVal[i]);
      memcpy(aNum, &v, 8);
    }else if( eType==SQLITE_FLOAT ){
      double r = sqlite3_value_double(apVal[i]);
      memcpy(aNum, &r, 8);
    }else if( eType!=SQLITE_NULL ){
      a = eType==SQLITE_TEXT ? (const void*)sqlite3_value_text(apVal[i])
                             : sqlite3_value_blob(apVal[i]);
      n = sqlite3_value_bytes(apVal[i]);
      if( a==0 && n>0 ) return SQLITE_NOMEM_BKPT;
      if( a==0 && p->db->mallocFailed ) return SQLITE_NOMEM_BKPT;
      memcpy(aNum, &n, 8);
    }
    rc = procSpoolGrow(p, p->nBuf + 9 + n);
    if( rc ) return rc;
    pOut = &p->aBuf[p->nBuf];
    pOut[0] = (u8)eType;
    p->nBuf++;
    p->nTotal++;
    if( eType!=SQLITE_NULL ){
      memcpy(&pOut[1], aNum, 8);
      if( n ) memcpy(&pOut[9], a, n);
      p->nBuf += 8 + n;
      p->nTotal += 8 + n;
    }
  }
  p->nRow++;
  if( p->nBuf>SQLITE_PROC_SPILL && !sqlite3TempInMemory(p->db) ){
    return procSpoolFlush(p);
  }
  return SQLITE_OK;
}
/* Make n bytes at p->iRead available */
static int procSpoolWindow(ProcSpool *p, i64 n, u8 **ppOut){
  if( p->iRead+n>p->nTotal ) return SQLITE_CORRUPT_BKPT;
  if( p->iRead<p->iOff || p->iRead+n>p->iOff+p->nBuf ){
    i64 nWant = MIN(MAX(n, 65536), p->nTotal-p->iRead);
    i64 iDone = 0;
    int rc = procSpoolGrow(p, nWant);
    assert( p->pFd!=0 );
    while( rc==SQLITE_OK && iDone<nWant ){
      int nn = (int)MIN(nWant-iDone, 65536);
      rc = sqlite3OsRead(p->pFd, &p->aBuf[iDone], nn, p->iRead+iDone);
      iDone += nn;
    }
    if( rc ){ p->nBuf = 0; return rc; }
    p->iOff = p->iRead;
    p->nBuf = nWant;
  }
  *ppOut = &p->aBuf[p->iRead - p->iOff];
  p->iRead += n;
  return SQLITE_OK;
}
/* Move to the next row.  Return SQLITE_ROW, SQLITE_DONE or an error. */
static int procSpoolNext(ProcSpool *p){
  int i, rc;
  if( !p->bReading ){
    if( p->pFd && (rc = procSpoolFlush(p))!=SQLITE_OK ) return rc;
    p->bReading = 1;
  }
  if( p->iRow>=p->nRow ) return SQLITE_DONE;
  for(i=0; i<p->nCol; i++){
    Mem *pMem = &p->aMem[i];
    u8 *a = 0;
    u8 eType;
    rc = procSpoolWindow(p, 1, &a);
    if( rc ) return rc;
    eType = a[0];
    if( eType==SQLITE_NULL ){
      sqlite3VdbeMemSetNull(pMem);
      continue;
    }
    rc = procSpoolWindow(p, 8, &a);
    if( rc ) return rc;
    if( eType==SQLITE_INTEGER ){
      i64 v;
      memcpy(&v, a, 8);
      sqlite3VdbeMemSetInt64(pMem, v);
    }else if( eType==SQLITE_FLOAT ){
      double r;
      memcpy(&r, a, 8);
      sqlite3VdbeMemSetDouble(pMem, r);
    }else{
      i64 n;
      memcpy(&n, a, 8);
      rc = procSpoolWindow(p, n, &a);
      if( rc ) return rc;
      rc = sqlite3VdbeMemSetStr(pMem, (const char*)a, n,
                 eType==SQLITE_TEXT ? SQLITE_UTF8 : 0, SQLITE_TRANSIENT);
      if( rc ) return rc;
      if( eType==SQLITE_TEXT ){
        rc = sqlite3VdbeChangeEncoding(pMem, ENC(p->db));
        if( rc ) return rc;
      }
    }
  }
  p->iRow++;
  return SQLITE_ROW;
}

/***************************************************************************
** Parser for CREATE PROCEDURE and CREATE FUNCTION
***************************************************************************/
struct ProcParser {
  sqlite3 *db;
  ProcRoutine *pR;
  const char *zStart;     /* Start of source text */
  const char *zEnd;       /* End of source text */
  const char *z;          /* Current token */
  int n;                  /* Size of the current token */
  int t;                  /* Type of the current token.  0 at the end */
  const char *zPrev;      /* End of the previous token */
  const char *zLine;      /* iLine is the line of this position */
  int iLine;
  int rc;
  char *zErr;             /* From sqlite3_malloc() */
  ProcScope *pScope;
  int nDepth;
  int nLabel;
  struct ProcLabel {
    char *zName; int iLabel; u8 bLoop; struct ProcLabel *pNext;
  } *pLabel;
  ProcSql **ppSqlTail;
  ProcName *pTemp;        /* TEMP tables that the routine creates */
  ProcName *pTarget;      /* Tables that the routine changes */
  /* Header information for the caller */
  u8 bReplace, bIfNot, bTemp;
  char *zSchema;
};

static int procLineOf(ProcParser *p, const char *z){
  while( p->zLine<z ){
    if( p->zLine[0]=='\n' ) p->iLine++;
    p->zLine++;
  }
  return p->iLine;
}
static void procError(ProcParser *p, const char *zFormat, ...){
  va_list ap;
  char *z;
  if( p->rc ) return;
  p->rc = SQLITE_ERROR;
  va_start(ap, zFormat);
  z = sqlite3_vmprintf(zFormat, ap);
  va_end(ap);
  p->zErr = sqlite3_mprintf("%z (line %d)", z, procLineOf(p, p->z));
}
static void procSyntax(ProcParser *p, const char *zExpect){
  if( p->t==0 ){
    procError(p, "incomplete routine body: expected %s", zExpect);
  }else{
    procError(p, "near \"%.*s\": syntax error: expected %s", p->n,p->z,zExpect);
  }
}
/* Allocate zeroed memory that lives as long as the routine */
static void *procAlloc(ProcParser *p, i64 n){
  ProcMemBlk *pNew = sqlite3_malloc64(ROUND8(sizeof(ProcMemBlk)) + n);
  if( pNew==0 ){
    p->rc = SQLITE_NOMEM_BKPT;
    return 0;
  }
  memset(pNew, 0, ROUND8(sizeof(ProcMemBlk)) + n);
  pNew->pNext = p->pR->pMem;
  p->pR->pMem = pNew;
  return (void*)((u8*)pNew + ROUND8(sizeof(ProcMemBlk)));
}
static char *procStrN(ProcParser *p, const char *z, i64 n){
  char *zNew = procAlloc(p, n+1);
  if( zNew ) memcpy(zNew, z, n);
  return zNew;
}
/* Find the token at z.  Comments and space are skipped. */
static const char *procToken(const char *z, const char *zEnd, int *pn, int *pt){
  while( z<zEnd ){
    i64 n = sqlite3GetToken((const u8*)z, pt);
    if( n<=0 ) break;
    if( *pt!=TK_SPACE && *pt!=TK_COMMENT ){
      if( n>zEnd-z ) n = zEnd-z;
      *pn = (int)n;
      return z;
    }
    z += n;
  }
  *pt = 0;
  *pn = 0;
  return zEnd;
}
/* True if a ':' follows position z.  *pzAfter is set to the byte after it. */
static int procColon(const char *z, const char *zEnd, const char **pzAfter){
  while( z<zEnd && sqlite3Isspace(z[0]) ) z++;
  if( z<zEnd && z[0]==':' ){
    *pzAfter = z+1;
    return 1;
  }
  return 0;
}
static void procGoto(ProcParser *p, const char *z){
  p->z = procToken(z, p->zEnd, &p->n, &p->t);
}
static void procNext(ProcParser *p){
  p->zPrev = p->z + p->n;
  procGoto(p, p->zPrev);
}
static int procIs(const char *z, int n, const char *zKw){
  return sqlite3StrNICmp(z, zKw, n)==0 && zKw[n]==0 && n>0;
}
#define procAt(P,KW) procIs((P)->z,(P)->n,KW)
static int procAccept(ProcParser *p, const char *zKw){
  if( p->rc==0 && procAt(p, zKw) ){
    procNext(p);
    return 1;
  }
  return 0;
}
static void procExpect(ProcParser *p, const char *zKw){
  if( p->rc==0 && !procAccept(p, zKw) ) procSyntax(p, zKw);
}
static int procIsName(ProcParser *p){
  return p->n>0 && p->t!=TK_BLOB && p->t!=TK_STRING && p->t!=TK_ILLEGAL
      && (p->z[0]=='"' || p->z[0]=='`' || p->z[0]=='['
          || (sqlite3IsIdChar((u8)p->z[0]) && !sqlite3Isdigit(p->z[0])));
}
static char *procName(ProcParser *p){
  char *z;
  if( p->rc ) return 0;
  if( !procIsName(p) ){
    procSyntax(p, "a name");
    return 0;
  }
  z = procStrN(p, p->z, p->n);
  if( z ) sqlite3Dequote(z);
  procNext(p);
  return z;
}
static ProcStmt *procNewStmt(ProcParser *p, u8 op){
  ProcStmt *pNew = procAlloc(p, sizeof(*pNew));
  if( pNew ){
    pNew->op = op;
    pNew->iLine = procLineOf(p, p->z);
  }
  return pNew;
}
static ProcSql *procNewSql(ProcParser *p, char *z, int iLine){
  ProcSql *pNew;
  if( p->rc ) return 0;
  pNew = procAlloc(p, sizeof(*pNew));
  if( pNew ){
    pNew->z = z;
    pNew->iLine = iLine;
    pNew->pScope = p->pScope;
    pNew->iSql = p->pR->nSql++;
    *p->ppSqlTail = pNew;
    p->ppSqlTail = &pNew->pNext;
  }
  return pNew;
}
static void procCheckToken(ProcParser *p){
  if( p->rc ) return;
  if( p->t==TK_VARIABLE ){
    procError(p, "bind parameter \"%.*s\" is not allowed in a routine",
              p->n, p->z);
  }else if( p->t==TK_ILLEGAL ){
    procError(p, "unrecognized token: \"%.*s\"", p->n, p->z);
  }
}
/* Read an expression up to a terminator.  The terminator is not consumed. */
#define STOP_COMMA 0x01
#define STOP_RP    0x02
#define STOP_THEN  0x04
#define STOP_DO    0x08
#define STOP_END   0x10
#define STOP_WHEN  0x20
static ProcSql *procExpr(ProcParser *p, int mStop){
  const char *zBegin = p->z;
  const char *zLast = p->z;
  int nParen = 0, nCase = 0;
  char *z;
  int iLine = procLineOf(p, p->z);
  while( p->rc==0 ){
    procCheckToken(p);
    if( p->t==0 || p->t==TK_SEMI ) break;
    if( nParen==0 && nCase==0 ){
      if( (mStop & STOP_COMMA) && p->t==TK_COMMA ) break;
      if( (mStop & STOP_RP) && p->t==TK_RP ) break;
      if( (mStop & STOP_THEN) && procAt(p,"THEN") ) break;
      if( (mStop & STOP_DO) && procAt(p,"DO") ) break;
      if( (mStop & STOP_END) && procAt(p,"END") ) break;
      if( (mStop & STOP_WHEN) && procAt(p,"WHEN") ) break;
    }
    if( p->t==TK_LP ) nParen++;
    if( p->t==TK_RP && --nParen<0 ){
      procSyntax(p, "an expression");
    }
    if( procAt(p,"CASE") ) nCase++;
    if( procAt(p,"END") && nCase>0 ) nCase--;
    procNext(p);
    zLast = p->zPrev;
  }
  if( p->rc ) return 0;
  if( zLast==zBegin ){
    procSyntax(p, "an expression");
    return 0;
  }
  z = procAlloc(p, (zLast-zBegin)+10);
  if( z==0 ) return 0;
  memcpy(z, "SELECT (", 8);
  memcpy(&z[8], zBegin, zLast-zBegin);
  z[8+(zLast-zBegin)] = ')';
  return procNewSql(p, z, iLine);
}

/* Find a variable that can be assigned */
static ProcVar *procFindVar(ProcScope *pScope, const char *zName){
  for(; pScope; pScope=pScope->pParent){
    ProcVar *pVar;
    for(pVar=pScope->pVar; pVar; pVar=pVar->pNext){
      if( sqlite3StrICmp(pVar->zName, zName)==0 ) return pVar;
    }
  }
  return 0;
}
static ProcVar *procTargetVar(ProcParser *p){
  const char *zAt = p->z;
  char *zName = procName(p);
  ProcVar *pVar;
  if( zName==0 ) return 0;
  pVar = procFindVar(p->pScope, zName);
  if( pVar==0 ){
    procGoto(p, zAt);
    procError(p, "undeclared variable: %s", zName);
  }
  return pVar;
}
static ProcArg *procTargetList(ProcParser *p){
  ProcArg *pFirst = 0, **pp = &pFirst;
  do{
    ProcArg *pNew = procAlloc(p, sizeof(*pNew));
    if( pNew==0 ) return 0;
    pNew->pVar = procTargetVar(p);
    *pp = pNew;
    pp = &pNew->pNext;
  }while( procAccept(p, ",") );
  return pFirst;
}
static ProcVar *procAddVar(ProcParser *p, ProcScope *pScope, char *zName){
  ProcVar *pNew, **pp;
  if( p->rc ) return 0;
  if( sqlite3IsRowid(zName) || sqlite3StrICmp(zName,"SQLSTATE")==0
   || sqlite3StrICmp(zName,"SQLCODE")==0 || sqlite3StrICmp(zName,"SQLERRM")==0
  ){
    procError(p, "reserved name used for a variable: %s", zName);
    return 0;
  }
  for(pp=&pScope->pVar; *pp; pp=&(*pp)->pNext){
    if( sqlite3StrICmp((*pp)->zName, zName)==0 ){
      procError(p, "duplicate variable: %s", zName);
      return 0;
    }
  }
  pNew = procAlloc(p, sizeof(*pNew));
  if( pNew ){
    pNew->zName = zName;
    pNew->aff = SQLITE_AFF_BLOB;
    pNew->iSlot = p->pR->nVar++;
    *pp = pNew;
  }
  return pNew;
}
static ProcScope *procPushScope(ProcParser *p, char *zLabel){
  ProcScope *pNew = procAlloc(p, sizeof(*pNew));
  if( pNew ){
    pNew->pParent = p->pScope;
    pNew->zLabel = zLabel;
    pNew->iFor = -1;
    p->pScope = pNew;
  }
  return pNew;
}
/* Read a type name such as DECIMAL(10,2).  Return the affinity.  The type
** ends at any of the words in azStop[], or at punctuation. */
static char procType(ProcParser *p, const char *const*azStop){
  const char *zBegin = p->z;
  const char *zLast = p->z;
  char *z;
  while( p->rc==0 && procIsName(p) ){
    int i;
    const char *zDummy;
    for(i=0; azStop[i] && !procAt(p, azStop[i]); i++){}
    if( azStop[i] ) break;
    if( procColon(p->z+p->n, p->zEnd, &zDummy) ) break;
    procNext(p);
    zLast = p->zPrev;
    if( p->t==TK_LP ){
      while( p->rc==0 && p->t!=TK_RP ){
        if( p->t==0 || p->t==TK_SEMI ) procSyntax(p, ")");
        procNext(p);
      }
      procNext(p);
      break;
    }
  }
  if( p->rc || zLast==zBegin ) return SQLITE_AFF_BLOB;
  z = procStrN(p, zBegin, zLast-zBegin);
  return z ? sqlite3AffinityType(z, 0) : SQLITE_AFF_BLOB;
}

/*** Embedded SQL ***/
static void procAddName(ProcParser *p, ProcName **pp, char *zDb, char *zName){
  ProcName *pNew = procAlloc(p, sizeof(*pNew));
  if( pNew ){
    pNew->zDb = zDb;
    pNew->zName = zName;
    pNew->pNext = *pp;
    *pp = pNew;
  }
}
/* The current token is the verb of a statement that writes.  Record which
** table it changes.  This does not move the parser. */
static void procRecordTarget(ProcParser *p){
  ProcParser s = *p;      /* Scan ahead with a copy */
  int bCreate = 0, bTemp = 0, bIndex = 0;
  char *zDb = 0, *zName;
  bCreate = procAt(&s,"CREATE");
  procNext(&s);
  while( s.t!=0 && s.t!=TK_SEMI ){
    if( procAt(&s,"TEMP") || procAt(&s,"TEMPORARY") ){
      bTemp = bCreate;
    }else if( procAt(&s,"INDEX") && bCreate ){
      bIndex = 1;
    }else if( procAt(&s,"OR") ){
      procNext(&s);       /* INSERT OR <algorithm> */
    }else if( procAt(&s,"INTO") || procAt(&s,"FROM") || procAt(&s,"TABLE")
           || procAt(&s,"VIEW") || procAt(&s,"IF") || procAt(&s,"NOT")
           || procAt(&s,"EXISTS") || procAt(&s,"UNIQUE")
           || procAt(&s,"VIRTUAL") || procAt(&s,"TRIGGER")
           || procAt(&s,"INDEX") ){
      /* skip */
    }else{
      break;
    }
    procNext(&s);
  }
  if( bIndex ){
    while( s.t!=0 && s.t!=TK_SEMI && !procAt(&s,"ON") ) procNext(&s);
    procNext(&s);
  }
  if( !procIsName(&s) ) zName = 0; else zName = procStrN(p, s.z, s.n);
  if( p->rc ) return;
  if( zName ){
    sqlite3Dequote(zName);
    procNext(&s);
    if( s.t==TK_DOT ){
      procNext(&s);
      zDb = zName;
      zName = procStrN(p, s.z, s.n);
      if( zName==0 ) return;
      sqlite3Dequote(zName);
    }
  }
  if( zDb && sqlite3StrICmp(zDb,"temp")==0 ) bTemp = 1;
  if( bTemp ){
    if( zName ) procAddName(p, &p->pTemp, 0, zName);
  }else{
    procAddName(p, &p->pTarget, zDb, zName);
  }
}
/* Parse one embedded SQL statement up to the semicolon */
static ProcSql *procSqlText(ProcParser *p, ProcArg **ppInto, u8 *pbDml){
  const char *zBegin = p->z;
  const char *zLast = p->z;
  const char *zInto = 0, *zInto2 = 0;
  int nParen = 0;
  int bMain = 0;          /* The main verb has been seen */
  int bSelect = 0;        /* The main verb is SELECT or VALUES */
  int bReturning = 0;
  int bTrigger = 0;       /* CREATE TRIGGER */
  int bCreate = procAt(p,"CREATE");
  int iTok = 0;
  int iLine = procLineOf(p, p->z);
  char *z;
  *pbDml = 0;
  while( p->rc==0 ){
    procCheckToken(p);
    if( p->t==0 ) break;
    if( p->t==TK_SEMI ){
      if( !bTrigger ) break;
      procNext(p);
      if( procAt(p,"END") ){
        procNext(p);
        zLast = p->zPrev;
        if( p->t==TK_SEMI || p->t==0 ) break;
      }
      continue;
    }
    if( bCreate && iTok<4 ){
      if( procAt(p,"TRIGGER") ) bTrigger = 1;
      if( procAt(p,"PROCEDURE") || procAt(p,"FUNCTION") ){
        procError(p, "routines cannot be created inside a routine");
      }
    }
    if( iTok==1 && (procAt(p,"PROCEDURE") || procAt(p,"FUNCTION")) ){
      procError(p, "routines cannot be dropped inside a routine");
    }
    if( nParen==0 && !bMain && !bCreate ){
      bMain = 1;
      if( procAt(p,"SELECT") || procAt(p,"VALUES") ){
        bSelect = 1;
      }else if( procAt(p,"INSERT") || procAt(p,"REPLACE")
             || procAt(p,"UPDATE") || procAt(p,"DELETE") ){
        *pbDml = 1;
        procRecordTarget(p);
      }else if( procAt(p,"DROP") || procAt(p,"ALTER") ){
        procRecordTarget(p);
      }else if( procAt(p,"ANALYZE") || procAt(p,"REINDEX") ){
        procAddName(p, &p->pTarget, 0, 0);
      }else{
        bMain = 0;
      }
    }else if( bCreate && iTok==0 ){
      procRecordTarget(p);
    }else if( nParen==0 && ppInto && bMain ){
      if( *pbDml && procAt(p,"RETURNING") ) bReturning = 1;
      if( (bSelect || bReturning) && procAt(p,"INTO") ){
        if( zInto ){
          procSyntax(p, "only one INTO clause");
          break;
        }
        zInto = p->z;
        procNext(p);
        *ppInto = procTargetList(p);
        zInto2 = p->zPrev;
        zLast = p->zPrev;
        iTok++;
        continue;
      }
    }
    if( p->t==TK_LP ) nParen++;
    if( p->t==TK_RP ) nParen--;
    procNext(p);
    zLast = p->zPrev;
    iTok++;
  }
  if( p->rc ) return 0;
  z = procStrN(p, zBegin, zLast-zBegin);
  if( z==0 ) return 0;
  if( zInto ) memset(&z[zInto-zBegin], ' ', zInto2-zInto);
  return procNewSql(p, z, iLine);
}

/*** Statements ***/
static ProcStmt *procStmt(ProcParser*);

/* Parse "stmt; stmt; ..." up to one of the given words, not consumed */
static ProcStmt *procStmtList(ProcParser *p, int mStop){
  ProcStmt *pFirst = 0, **pp = &pFirst;
  while( p->rc==0 ){
    if( procAt(p,"END") ) break;
    if( mStop && (procAt(p,"ELSE") || procAt(p,"ELSEIF")
                  || procAt(p,"WHEN") || procAt(p,"UNTIL")) ) break;
    if( p->t==0 ){
      procSyntax(p, "END");
      break;
    }
    *pp = procStmt(p);
    if( p->rc ) break;
    while( *pp ) pp = &(*pp)->pNext;
    if( p->t!=TK_SEMI ){
      procSyntax(p, "\";\"");
      break;
    }
    procNext(p);
  }
  return pFirst;
}
static struct ProcLabel *procFindLabel(ProcParser *p, const char *zName){
  struct ProcLabel *pL;
  for(pL=p->pLabel; pL; pL=pL->pNext){
    if( pL->zName && sqlite3StrICmp(pL->zName, zName)==0 ) break;
  }
  return pL;
}
static int procPushLabel(ProcParser *p, char *zName, int bLoop){
  struct ProcLabel *pL;
  if( p->rc ) return 0;
  if( zName && procFindLabel(p, zName) ){
    procError(p, "duplicate label: %s", zName);
    return 0;
  }
  pL = procAlloc(p, sizeof(*pL));
  if( pL==0 ) return 0;
  pL->zName = zName;
  pL->iLabel = ++p->nLabel;
  pL->bLoop = (u8)bLoop;
  pL->pNext = p->pLabel;
  p->pLabel = pL;
  return pL->iLabel;
}
static void procPopLabel(ProcParser *p){
  if( p->rc==0 ) p->pLabel = p->pLabel->pNext;
}
/* Parse the optional label after END */
static void procEndLabel(ProcParser *p, const char *zLabel){
  if( p->rc==0 && procIsName(p) ){
    char *z = procName(p);
    if( z && (zLabel==0 || sqlite3StrICmp(z, zLabel)!=0) ){
      procError(p, "END label \"%s\" does not match", z);
    }
  }
}
/* SQLSTATE [VALUE] 'xxxxx' */
static void procState(ProcParser *p, char *zOut){
  int i;
  procExpect(p, "SQLSTATE");
  procAccept(p, "VALUE");
  if( p->rc ) return;
  if( p->t!=TK_STRING || p->n!=7 ){
    procSyntax(p, "a five-character SQLSTATE string");
    return;
  }
  for(i=0; i<5; i++) zOut[i] = (char)sqlite3Toupper(p->z[i+1]);
  zOut[5] = 0;
  if( zOut[0]=='0' && zOut[1]=='0' ){
    procError(p, "SQLSTATE class 00 is not a condition");
  }
  procNext(p);
}
static ProcCondVal *procFindCond(ProcParser *p, const char *zName){
  ProcScope *pS;
  for(pS=p->pScope; pS; pS=pS->pParent){
    ProcCondVal *pC;
    for(pC=pS->pCondName; pC; pC=pC->pNext){
      if( sqlite3StrICmp(pC->zName, zName)==0 ) return pC;
    }
  }
  procError(p, "undeclared condition: %s", zName);
  return 0;
}
static ProcCondVal *procCondVal(ProcParser *p){
  ProcCondVal *pNew = procAlloc(p, sizeof(*pNew));
  if( pNew==0 || p->rc ) return 0;
  if( procAccept(p,"SQLEXCEPTION") ){
    pNew->eType = PCOND_EXCEPTION;
  }else if( procAccept(p,"SQLWARNING") ){
    pNew->eType = PCOND_WARNING;
  }else if( procAccept(p,"NOT") ){
    procExpect(p, "FOUND");
    pNew->eType = PCOND_NOTFOUND;
  }else if( procAt(p,"SQLSTATE") ){
    pNew->eType = PCOND_STATE;
    procState(p, pNew->zState);
  }else if( p->t==TK_INTEGER ){
    pNew->eType = PCOND_CODE;
    pNew->iCode = sqlite3Atoi(p->z);
    procNext(p);
  }else{
    char *zName = procName(p);
    ProcCondVal *pC = zName ? procFindCond(p, zName) : 0;
    if( pC ){
      *pNew = *pC;
      pNew->pNext = 0;
    }
  }
  return pNew;
}
/* DECLARE.  Handlers, cursors and conditions go into the block and scope.
** Variables become PS_DECLARE statements. */
static ProcStmt *procDeclare(ProcParser *p, ProcStmt *pBlock){
  static const char *const azStop[] = { "DEFAULT", 0 };
  ProcScope *pScope = pBlock->pScope;
  ProcStmt *pFirst = 0, **ppS = &pFirst;
  int eHand = 0;
  procExpect(p, "DECLARE");
  if( procAt(p,"CONTINUE") ) eHand = PHAND_CONTINUE;
  if( procAt(p,"EXIT") ) eHand = PHAND_EXIT;
  if( procAt(p,"UNDO") ) eHand = PHAND_UNDO;
  if( eHand ){
    ProcParser s = *p;
    procNext(&s);
    if( !procAt(&s,"HANDLER") ) eHand = 0;   /* Variable named "exit" */
  }
  if( eHand ){
    ProcHandler *pH = procAlloc(p, sizeof(*pH));
    ProcHandler **ppH;
    ProcCondVal **ppC;
    ProcScope *pS;
    if( pH==0 ) return 0;
    procNext(p);
    procNext(p);
    procExpect(p, "FOR");
    pH->eType = (u8)eHand;
    if( eHand==PHAND_UNDO ){
      if( p->pR->bFunc ) procError(p, "UNDO handler in a function");
      pBlock->bUndo = 1;
    }
    ppC = &pH->pCond;
    do{
      *ppC = procCondVal(p);
      if( *ppC==0 ) return 0;
      ppC = &(*ppC)->pNext;
    }while( procAccept(p, ",") );
    pS = procPushScope(p, 0);
    if( pS ){
      pS->bHandler = 1;
      pH->pBody = procStmt(p);
      p->pScope = pS->pParent;
    }
    for(ppH=&pBlock->pHandler; *ppH; ppH=&(*ppH)->pNext){}
    *ppH = pH;
    return 0;
  }else{
    char *zName = procName(p);
    ProcVar *pVar;
    ProcVar *pFirstVar;
    char aff;
    int nVar = 1;
    ProcSql *pDflt = 0;
    if( zName==0 ) return 0;
    if( procAccept(p,"CURSOR") ){
      ProcCurDef *pCur = procAlloc(p, sizeof(*pCur));
      ProcCurDef *pX;
      u8 bDml;
      procExpect(p, "FOR");
      if( p->rc ) return 0;
      for(pX=pScope->pCur; pX; pX=pX->pNext){
        if( sqlite3StrICmp(pX->zName, zName)==0 ){
          procError(p, "duplicate cursor: %s", zName);
          return 0;
        }
      }
      if( !procAt(p,"SELECT") && !procAt(p,"WITH") && !procAt(p,"VALUES") ){
        procSyntax(p, "SELECT");
        return 0;
      }
      pCur->zName = zName;
      pCur->iCur = p->pR->nCur++;
      pCur->pSql = procSqlText(p, 0, &bDml);
      if( bDml ) procError(p, "a cursor must be a SELECT");
      pCur->pNext = pScope->pCur;
      pScope->pCur = pCur;
      return 0;
    }
    if( procAccept(p,"CONDITION") ){
      ProcCondVal *pC;
      procExpect(p, "FOR");
      pC = procCondVal(p);
      if( pC==0 || p->rc ) return 0;
      if( pC->eType!=PCOND_STATE && pC->eType!=PCOND_CODE ){
        procError(p, "a condition must be an SQLSTATE or a result code");
      }
      pC->zName = zName;
      pC->pNext = pScope->pCondName;
      pScope->pCondName = pC;
      return 0;
    }
    pFirstVar = pVar = procAddVar(p, pScope, zName);
    while( procAccept(p, ",") ){
      zName = procName(p);
      if( zName ) procAddVar(p, pScope, zName);
      nVar++;
    }
    aff = procType(p, azStop);
    if( procAccept(p,"DEFAULT") ) pDflt = procExpr(p, 0);
    if( p->rc ) return 0;
    for(pVar=pFirstVar; pVar; pVar=pVar->pNext){
      ProcStmt *pS = procNewStmt(p, PS_DECLARE);
      if( pS==0 ) return 0;
      pVar->aff = aff;
      pS->pVar = pVar;
      pS->pSql = pDflt;
      *ppS = pS;
      ppS = &pS->pNext;
    }
    return pFirst;
  }
}
static ProcStmt *procBlock(ProcParser *p, char *zLabel){
  ProcStmt *pNew = procNewStmt(p, PS_BLOCK);
  ProcStmt **pp;
  if( pNew==0 ) return 0;
  procExpect(p, "BEGIN");
  procAccept(p, "ATOMIC");
  pNew->pScope = procPushScope(p, zLabel);
  pNew->iLabel = procPushLabel(p, zLabel, 0);
  if( p->rc ) return 0;
  pp = &pNew->pBody;
  while( p->rc==0 && procAt(p,"DECLARE") ){
    *pp = procDeclare(p, pNew);
    while( p->rc==0 && *pp ) pp = &(*pp)->pNext;
    procExpect(p, ";");
  }
  if( p->rc ) return 0;
  *pp = procStmtList(p, 0);
  procExpect(p, "END");
  procEndLabel(p, zLabel);
  if( p->rc ) return 0;
  procPopLabel(p);
  p->pScope = pNew->pScope->pParent;
  return pNew;
}
static ProcStmt *procIf(ProcParser *p){
  ProcStmt *pNew = procNewStmt(p, PS_IF);
  ProcStmt *pLast = pNew;
  if( pNew==0 ) return 0;
  procNext(p);
  pNew->pSql = procExpr(p, STOP_THEN);
  procExpect(p, "THEN");
  pNew->pBody = procStmtList(p, 1);
  while( p->rc==0 && procAt(p,"ELSEIF") ){
    ProcStmt *pX = procNewStmt(p, PS_IF);
    if( pX==0 ) return 0;
    procNext(p);
    pX->pSql = procExpr(p, STOP_THEN);
    procExpect(p, "THEN");
    pX->pBody = procStmtList(p, 1);
    pLast->pElse = pX;
    pLast = pX;
  }
  if( procAccept(p,"ELSE") ) pLast->pElse = procStmtList(p, 0);
  procExpect(p, "END");
  procExpect(p, "IF");
  return pNew;
}
static ProcStmt *procCase(ProcParser *p){
  ProcStmt *pNew = procNewStmt(p, PS_CASE);
  ProcStmt **pp;
  if( pNew==0 ) return 0;
  pp = &pNew->pElse;
  procNext(p);
  if( !procAt(p,"WHEN") ) pNew->pSql = procExpr(p, STOP_WHEN);
  if( p->rc==0 && !procAt(p,"WHEN") ) procSyntax(p, "WHEN");
  while( p->rc==0 && procAt(p,"WHEN") ){
    ProcStmt *pX = procNewStmt(p, PS_WHEN);
    if( pX==0 ) return 0;
    procNext(p);
    pX->pSql = procExpr(p, STOP_THEN);
    procExpect(p, "THEN");
    pX->pBody = procStmtList(p, 1);
    *pp = pX;
    pp = &pX->pNext;
  }
  if( p->rc==0 && procAt(p,"ELSE") ){
    ProcStmt *pX = procNewStmt(p, PS_WHEN);
    if( pX==0 ) return 0;
    procNext(p);
    pX->pBody = procStmtList(p, 0);
    *pp = pX;
  }
  procExpect(p, "END");
  procExpect(p, "CASE");
  return pNew;
}
static ProcStmt *procLoop(ProcParser *p, char *zLabel){
  ProcStmt *pNew = procNewStmt(p, 0);
  const char *zKw;
  if( pNew==0 ) return 0;
  if( procAccept(p,"WHILE") ){
    zKw = "WHILE";
    pNew->op = PS_WHILE;
    pNew->pSql = procExpr(p, STOP_DO);
    procExpect(p, "DO");
    pNew->iLabel = procPushLabel(p, zLabel, 1);
    pNew->pBody = procStmtList(p, 0);
  }else if( procAccept(p,"REPEAT") ){
    zKw = "REPEAT";
    pNew->op = PS_REPEAT;
    pNew->iLabel = procPushLabel(p, zLabel, 1);
    pNew->pBody = procStmtList(p, 1);
    procExpect(p, "UNTIL");
    pNew->pSql = procExpr(p, STOP_END);
  }else if( procAccept(p,"LOOP") ){
    zKw = "LOOP";
    pNew->op = PS_LOOP;
    pNew->iLabel = procPushLabel(p, zLabel, 1);
    pNew->pBody = procStmtList(p, 0);
  }else{
    /* FOR name AS select DO ... END FOR
    ** The end of the SELECT is found with a scan for DO at depth zero. */
    ProcScope *pScope;
    ProcParser s;
    const char *zSave;
    char *zName;
    int nParen = 0;
    u8 bDml = 0;
    zKw = "FOR";
    pNew->op = PS_FOR;
    procExpect(p, "FOR");
    zName = procName(p);
    procExpect(p, "AS");
    if( p->rc ) return 0;
    if( !procAt(p,"SELECT") && !procAt(p,"WITH") && !procAt(p,"VALUES") ){
      procSyntax(p, "SELECT");
      return 0;
    }
    s = *p;
    while( s.t!=0 && s.t!=TK_SEMI && !(nParen==0 && procAt(&s,"DO")) ){
      if( s.t==TK_LP ) nParen++;
      if( s.t==TK_RP ) nParen--;
      procNext(&s);
    }
    if( !procAt(&s,"DO") ){
      procGoto(p, s.z);
      procSyntax(p, "DO");
      return 0;
    }
    zSave = p->zEnd;
    p->zEnd = s.z;
    pNew->pSql = procSqlText(p, 0, &bDml);
    p->zEnd = zSave;
    if( p->rc ) return 0;
    if( bDml ) procError(p, "a FOR loop must use a SELECT");
    procGoto(p, s.z);
    procExpect(p, "DO");
    pScope = procPushScope(p, zName);
    if( pScope==0 ) return 0;
    pScope->iFor = p->pR->nFor++;
    pNew->pScope = pScope;
    pNew->iLabel = procPushLabel(p, zLabel, 1);
    pNew->pBody = procStmtList(p, 0);
    p->pScope = pScope->pParent;
  }
  procExpect(p, "END");
  procExpect(p, zKw);
  procEndLabel(p, zLabel);
  procPopLabel(p);
  return pNew;
}
static ProcCurDef *procCursorRef(ProcParser *p){
  char *zName = procName(p);
  ProcScope *pS;
  if( zName==0 ) return 0;
  for(pS=p->pScope; pS; pS=pS->pParent){
    ProcCurDef *pC;
    for(pC=pS->pCur; pC; pC=pC->pNext){
      if( sqlite3StrICmp(pC->zName, zName)==0 ) return pC;
    }
  }
  procError(p, "undeclared cursor: %s", zName);
  return 0;
}
static ProcStmt *procStmt2(ProcParser *p){
  ProcStmt *pNew = 0;
  char *zLabel = 0;
  const char *zAfter;

  if( procIsName(p) && procColon(p->z+p->n, p->zEnd, &zAfter) ){
    zLabel = procName(p);
    p->rc = p->rc==SQLITE_ERROR ? SQLITE_OK : p->rc;
    procGoto(p, zAfter);
    if( !procAt(p,"BEGIN") && !procAt(p,"WHILE") && !procAt(p,"LOOP")
     && !procAt(p,"REPEAT") && !procAt(p,"FOR") ){
      procSyntax(p, "BEGIN or a loop after the label");
      return 0;
    }
  }
  if( procAt(p,"BEGIN") ) return procBlock(p, zLabel);
  if( procAt(p,"WHILE") || procAt(p,"LOOP") || procAt(p,"REPEAT")
   || procAt(p,"FOR") ) return procLoop(p, zLabel);
  if( procAt(p,"IF") ) return procIf(p);
  if( procAt(p,"CASE") ) return procCase(p);

  if( procAt(p,"SET") ){
    ProcStmt **pp = &pNew;
    procNext(p);
    do{
      ProcStmt *pX = procNewStmt(p, PS_SET);
      if( pX==0 ) return 0;
      pX->pVar = procTargetVar(p);
      if( p->rc==0 && p->t!=TK_EQ ) procSyntax(p, "\"=\"");
      if( p->rc ) return 0;
      procNext(p);
      pX->pSql = procExpr(p, STOP_COMMA);
      *pp = pX;
      pp = &pX->pNext;
    }while( procAccept(p, ",") );
    return pNew;
  }
  if( procAt(p,"LEAVE") || procAt(p,"ITERATE") ){
    int bIter = procAt(p,"ITERATE");
    struct ProcLabel *pL;
    char *z;
    pNew = procNewStmt(p, bIter ? PS_ITERATE : PS_LEAVE);
    if( pNew==0 ) return 0;
    procNext(p);
    z = procName(p);
    if( z==0 ) return 0;
    pL = procFindLabel(p, z);
    if( pL==0 || (bIter && !pL->bLoop) ){
      procError(p, "%s with no matching label: %s",
                bIter ? "ITERATE" : "LEAVE", z);
      return 0;
    }
    pNew->iLabel = pL->iLabel;
    return pNew;
  }
  if( procAt(p,"RETURN") ){
    pNew = procNewStmt(p, PS_RETURN);
    if( pNew==0 ) return 0;
    procNext(p);
    if( p->pR->bFunc ){
      pNew->pSql = procExpr(p, 0);
    }else if( p->t!=TK_SEMI && p->t!=0 ){
      procError(p, "RETURN with a value in a procedure");
    }
    return pNew;
  }
  if( procAt(p,"OPEN") || procAt(p,"CLOSE") ){
    pNew = procNewStmt(p, procAt(p,"OPEN") ? PS_OPEN : PS_CLOSE);
    if( pNew==0 ) return 0;
    procNext(p);
    pNew->pCur = procCursorRef(p);
    return pNew;
  }
  if( procAt(p,"FETCH") ){
    pNew = procNewStmt(p, PS_FETCH);
    if( pNew==0 ) return 0;
    procNext(p);
    if( procAccept(p,"NEXT") ){
      procExpect(p, "FROM");
    }else{
      procAccept(p, "FROM");
    }
    pNew->pCur = procCursorRef(p);
    procExpect(p, "INTO");
    if( p->rc==0 ) pNew->pArg = procTargetList(p);
    return pNew;
  }
  if( procAt(p,"CALL") ){
    ProcArg **pp;
    pNew = procNewStmt(p, PS_CALL);
    if( pNew==0 ) return 0;
    procNext(p);
    pNew->zName = procName(p);
    if( p->rc==0 && p->t==TK_DOT ){
      procNext(p);
      pNew->zDb = pNew->zName;
      pNew->zName = procName(p);
    }
    if( p->pR->bFunc ) procError(p, "CALL in a function");
    if( p->rc ) return 0;
    procAddName(p, &p->pR->pCallee, pNew->zDb, pNew->zName);
    if( p->t==TK_LP ){
      procNext(p);
      pp = &pNew->pArg;
      while( p->rc==0 && p->t!=TK_RP ){
        ProcArg *pA = procAlloc(p, sizeof(*pA));
        const char *zBegin = p->z;
        int n = p->n;
        int bName = procIsName(p);
        if( pA==0 ) return 0;
        pA->pExpr = procExpr(p, STOP_COMMA|STOP_RP);
        if( p->rc ) return 0;
        if( bName && p->zPrev==zBegin+n ){
          char *z = procStrN(p, zBegin, n);
          if( z==0 ) return 0;
          sqlite3Dequote(z);
          pA->pVar = procFindVar(p->pScope, z);
        }
        *pp = pA;
        pp = &pA->pNext;
        if( p->t==TK_COMMA ){
          procNext(p);
          if( p->t==TK_RP ) procSyntax(p, "an expression");
        }
      }
      procExpect(p, ")");
    }
    return pNew;
  }
  if( procAt(p,"SIGNAL") || procAt(p,"RESIGNAL") ){
    int bRe = procAt(p,"RESIGNAL");
    pNew = procNewStmt(p, bRe ? PS_RESIGNAL : PS_SIGNAL);
    if( pNew==0 ) return 0;
    if( bRe ){
      ProcScope *pS;
      for(pS=p->pScope; pS && !pS->bHandler; pS=pS->pParent){}
      if( pS==0 ){
        procError(p, "RESIGNAL outside of a handler");
        return 0;
      }
    }
    procNext(p);
    if( !bRe || (p->t!=TK_SEMI && p->t!=0 && !procAt(p,"SET")) ){
      pNew->pCond = procCondVal(p);
      if( p->rc==0 && pNew->pCond && pNew->pCond->eType!=PCOND_STATE ){
        procError(p, "SIGNAL needs an SQLSTATE");
      }
    }
    if( procAccept(p,"SET") ){
      procExpect(p, "MESSAGE_TEXT");
      if( p->rc==0 && p->t!=TK_EQ ) procSyntax(p, "\"=\"");
      if( p->rc ) return 0;
      procNext(p);
      pNew->pSql = procExpr(p, 0);
    }
    return pNew;
  }
  if( procAt(p,"SAVEPOINT") || procAt(p,"RELEASE") || procAt(p,"ROLLBACK") ){
    int op = procAt(p,"SAVEPOINT") ? PS_SAVEPOINT :
             procAt(p,"RELEASE") ? PS_RELEASE : PS_ROLLBACK;
    pNew = procNewStmt(p, (u8)op);
    if( pNew==0 ) return 0;
    if( p->pR->bFunc ){
      procError(p, "savepoint in a function");
      return 0;
    }
    procNext(p);
    if( op==PS_ROLLBACK ){
      procAccept(p, "TRANSACTION");
      if( !procAt(p,"TO") ){
        procError(p, "only ROLLBACK TO a savepoint is allowed in a routine");
        return 0;
      }
      procNext(p);
    }
    if( op!=PS_SAVEPOINT ) procAccept(p, "SAVEPOINT");
    pNew->zName = procName(p);
    return pNew;
  }
  if( procAt(p,"DECLARE") ){
    procError(p, "DECLARE must come first in a BEGIN block");
    return 0;
  }
  if( procAt(p,"SELECT") || procAt(p,"VALUES") || procAt(p,"WITH")
   || procAt(p,"INSERT") || procAt(p,"REPLACE") || procAt(p,"UPDATE")
   || procAt(p,"DELETE") || procAt(p,"CREATE") || procAt(p,"DROP")
   || procAt(p,"ALTER") || procAt(p,"ANALYZE") || procAt(p,"REINDEX")
  ){
    int bQuery = procAt(p,"SELECT") || procAt(p,"VALUES") || procAt(p,"WITH");
    pNew = procNewStmt(p, PS_SQL);
    if( pNew==0 ) return 0;
    pNew->pSql = procSqlText(p, &pNew->pArg, &pNew->bDml);
    if( p->pR->bFunc && p->rc==0 ){
      if( !bQuery || pNew->bDml ){
        procError(p, "a function cannot modify the database");
      }else if( pNew->pArg==0 ){
        procError(p, "a SELECT in a function needs an INTO clause");
      }
    }
    return pNew;
  }
  if( procAt(p,"COMMIT") || procAt(p,"PRAGMA") || procAt(p,"ATTACH")
   || procAt(p,"DETACH") || procAt(p,"VACUUM") || procAt(p,"EXPLAIN") ){
    procError(p, "%.*s is not allowed in a routine", p->n, p->z);
    return 0;
  }
  procSyntax(p, "a statement");
  return 0;
}
static ProcStmt *procStmt(ProcParser *p){
  ProcStmt *pRet;
  if( p->rc ) return 0;
  if( ++p->nDepth>PROC_MAX_NEST ){
    procError(p, "statements nested too deep");
    return 0;
  }
  pRet = procStmt2(p);
  p->nDepth--;
  return pRet;
}

static void procInstFree(ProcInst *pI){
  ProcRoutine *pR = pI->pR;
  int i;
  for(i=0; i<pR->nSql; i++){
    sqlite3_finalize(pI->aCache[i].pStmt);
    sqlite3_free(pI->aCache[i].b.aRef);
  }
  for(i=0; i<pR->nVar; i++) sqlite3ValueFree(pI->apVar[i]);
  for(i=0; i<pR->nCur; i++) procSpoolFree(pI->apCur[i]);
  for(i=0; i<pR->nFor; i++){
    procSpoolFree(pI->apFor[i]);
    sqlite3_free(pI->azForSig[i]);
  }
  sqlite3_free(pI);
}
static void procUnref(void *pArg){
  ProcRoutine *pR = (ProcRoutine*)pArg;
  if( pR==0 || --pR->nRef>0 ) return;
  while( pR->pFree ){
    ProcInst *pI = pR->pFree;
    pR->pFree = pI->pNext;
    procInstFree(pI);
  }
  while( pR->pMem ){
    ProcMemBlk *pM = pR->pMem;
    pR->pMem = pM->pNext;
    sqlite3_free(pM);
  }
  sqlite3_free(pR->zKey);
  sqlite3_free(pR->zDb);
  sqlite3_free(pR);
}

/* Parse the source text of a routine.  The parser object is an output too,
** because the header has options for the CREATE statement. */
static ProcRoutine *procParse(sqlite3 *db, const char *z, i64 n, ProcParser *p){
  static const char *const azParamStop[] = { "DEFAULT", 0 };
  static const char *const azRetStop[] = {
    "BEGIN", "RETURN", "DETERMINISTIC", "NOT", "READS", "MODIFIES",
    "CONTAINS", "NO", "LANGUAGE", "IF", "CASE", "WHILE", "LOOP", "REPEAT",
    "FOR", 0
  };
  ProcRoutine *pR;
  ProcName *pT;
  memset(p, 0, sizeof(*p));
  p->db = db;
  p->zStart = p->zLine = p->zPrev = z;
  p->zEnd = &z[n];
  p->iLine = 1;
  pR = sqlite3_malloc64(sizeof(*pR));
  if( pR==0 ){
    p->rc = SQLITE_NOMEM_BKPT;
    return 0;
  }
  memset(pR, 0, sizeof(*pR));
  pR->nRef = 1;
  p->pR = pR;
  p->ppSqlTail = &pR->pSqlList;
  pR->zSql = procStrN(p, z, n);

  procGoto(p, z);
  procExpect(p, "CREATE");
  if( procAccept(p,"OR") ){
    procExpect(p, "REPLACE");
    p->bReplace = 1;
  }
  if( procAccept(p,"TEMP") || procAccept(p,"TEMPORARY") ) p->bTemp = 1;
  if( procAccept(p,"FUNCTION") ){
    pR->bFunc = 1;
  }else{
    procExpect(p, "PROCEDURE");
  }
  if( procAccept(p,"IF") ){
    procExpect(p, "NOT");
    procExpect(p, "EXISTS");
    p->bIfNot = 1;
  }
  pR->zName = procName(p);
  if( p->rc==0 && p->t==TK_DOT ){
    procNext(p);
    p->zSchema = pR->zName;
    pR->zName = procName(p);
  }
  pR->pParam = procPushScope(p, pR->zName);
  procExpect(p, "(");
  while( p->rc==0 && p->t!=TK_RP ){
    ProcVar *pVar;
    char *zName;
    u8 eMode = PMODE_IN;
    if( procAccept(p,"IN") ){
      eMode = PMODE_IN;
    }else if( procAt(p,"OUT") || procAt(p,"INOUT") ){
      eMode = procAt(p,"OUT") ? PMODE_OUT : PMODE_INOUT;
      if( pR->bFunc ) procError(p, "a function can only have IN parameters");
      procNext(p);
    }
    zName = procName(p);
    if( zName==0 ) break;
    pVar = procAddVar(p, pR->pParam, zName);
    if( pVar==0 ) break;
    pVar->eMode = eMode;
    pVar->aff = procType(p, azParamStop);
    if( procAccept(p,"DEFAULT") ){
      ProcScope *pSave = p->pScope;
      p->pScope = 0;      /* A default cannot refer to other parameters */
      pVar->pDflt = procExpr(p, STOP_COMMA|STOP_RP);
      p->pScope = pSave;
    }
    pR->nParam++;
    if( p->t==TK_COMMA ){
      procNext(p);
      if( p->t==TK_RP ) procSyntax(p, "a parameter");
    }else if( p->t!=TK_RP ){
      procSyntax(p, "\",\" or \")\"");
    }
  }
  procExpect(p, ")");
  if( pR->bFunc ){
    procExpect(p, "RETURNS");
    if( p->rc==0 && !procIsName(p) ) procSyntax(p, "a type");
    pR->affRet = procType(p, azRetStop);
  }
  while( p->rc==0 ){
    if( procAccept(p,"DETERMINISTIC") ){
      pR->bDeterministic = 1;
    }else if( procAt(p,"NOT") ){
      procNext(p);
      procExpect(p, "DETERMINISTIC");
    }else if( procAt(p,"READS") || procAt(p,"MODIFIES") ){
      pR->eAccess = procAt(p,"READS") ? 1 : 2;
      procNext(p);
      procExpect(p, "SQL");
      procExpect(p, "DATA");
    }else if( procAt(p,"CONTAINS") || procAt(p,"NO") ){
      procNext(p);
      procExpect(p, "SQL");
    }else if( procAccept(p,"LANGUAGE") ){
      procExpect(p, "SQL");
    }else{
      break;
    }
  }
  pR->pBody = procStmt(p);
  if( p->rc==0 && p->t==TK_SEMI ) procNext(p);
  if( p->rc==0 && p->t!=0 ) procSyntax(p, "end of the routine");
  for(pT=p->pTarget; pT && p->rc==0; pT=pT->pNext){
    ProcName *pX = 0;
    if( pT->zDb==0 && pT->zName ){
      for(pX=p->pTemp; pX && sqlite3StrICmp(pX->zName,pT->zName); pX=pX->pNext){}
    }
    if( pX==0 ) pR->bWrites = 1;
  }
  if( p->rc ){
    procUnref(pR);
    p->pR = 0;
    return 0;
  }
  return pR;
}

/*
** z[] is the start of a CREATE PROCEDURE or CREATE FUNCTION statement, or
** begins at the PROCEDURE or FUNCTION keyword.  Return a pointer to the
** semicolon that ends the statement, or NULL if there is none.  This only
** looks at the nesting of keywords, and so works for invalid text as well.
*/
const char *sqlite3ProcEnd(const char *z){
  const char *zEnd = z + strlen(z);
  int nDepth = 0;
  int nParen = 0;
  int bStart = 0;         /* At the start of a statement */
  int bEnd = 0;           /* The previous token was END */
  int bSeen = 0;          /* The body has started */
  int bParam = 0;         /* The parameter list has ended */
  int bHdr = 0;           /* Between the parameter list and the body */
  int bType = 0;          /* RETURNS has been seen in the header */
  int n, t;
  z = procToken(z, zEnd, &n, &t);
  while( t!=0 ){
    int bNext = 0, bNewEnd = 0;
    const char *zAfter = z+n;
    const char *zColon;
#define KW(X) procIs(z,n,X)
    if( t==TK_SEMI ){
      if( nDepth<=0 && nParen<=0 ) return z;
      bNext = 1;
    }else if( t==TK_LP ){
      nParen++;
    }else if( t==TK_RP ){
      nParen--;
      if( nParen==0 && !bParam ){
        bParam = bHdr = 1;
      }
      bNext = nParen==0 && bHdr;
    }else if( KW("END") ){
      nDepth--;
      bNewEnd = 1;
    }else if( KW("BEGIN") ){
      nDepth++;
      bNext = bSeen = 1;
    }else if( KW("CASE") ){
      if( !bEnd ) nDepth++;
      if( bStart ) bSeen = 1;
    }else if( KW("IF") || KW("WHILE") || KW("LOOP") || KW("REPEAT")
           || KW("FOR") ){
      if( bStart && !bEnd ){
        nDepth++;
        bSeen = 1;
        bNext = KW("LOOP") || KW("REPEAT");
      }
    }else if( KW("THEN") || KW("ELSE") || KW("DO") ){
      bNext = nParen==0;
    }else if( (bStart || !bSeen) && procColon(z+n, zEnd, &zColon) ){
      zAfter = zColon;
      bNext = 1;
    }else if( bHdr && nParen==0 ){
      /* The return type and the options come before the body.  The body can
      ** begin after any of them.  Any other word is the start of the body. */
      if( KW("RETURNS") ){
        bType = bNext = 1;
      }else if( KW("DETERMINISTIC") || KW("NOT") || KW("READS")
             || KW("MODIFIES") || KW("CONTAINS") || KW("NO") || KW("SQL")
             || KW("DATA") || KW("LANGUAGE") || (bType && !KW("RETURN")) ){
        bNext = 1;
      }else{
        bHdr = 0;
      }
    }
    if( bSeen ) bHdr = 0;
#undef KW
    bStart = bNext;
    bEnd = bNewEnd;
    z = procToken(zAfter, zEnd, &n, &t);
  }
  return 0;
}

/***************************************************************************
** Variables in embedded SQL.  Called by the name resolver.
***************************************************************************/
/* Fill in *pOut and return 1 if there is a variable with this name */
static int procFindRef(
  ProcBind *pB, const char *zTab, const char *zCol, ProcRef *pOut
){
  ProcScope *pS;
  memset(pOut, 0, sizeof(*pOut));
  for(pS=pB->pScope; pS; pS=pS->pParent){
    if( zTab && (pS->zLabel==0 || sqlite3StrICmp(pS->zLabel, zTab)!=0) ){
      continue;
    }
    if( pS->iFor>=0 ){
      ProcSpool *pSpool = pB->pInst ? pB->pInst->apFor[pS->iFor] : 0;
      int i;
      for(i=0; pSpool && i<pSpool->nCol; i++){
        if( sqlite3StrICmp(pSpool->azName[i], zCol)==0 ){
          pOut->eKind = PREF_FOR;
          pOut->iFor = pS->iFor;
          pOut->iCol = i;
          return 1;
        }
      }
    }else{
      ProcVar *pV;
      for(pV=pS->pVar; pV; pV=pV->pNext){
        if( sqlite3StrICmp(pV->zName, zCol)==0 ){
          pOut->eKind = PREF_VAR;
          pOut->iCol = pV->iSlot;
          return 1;
        }
      }
    }
    if( pS->bHandler && zTab==0 ){
      if( sqlite3StrICmp(zCol,"SQLSTATE")==0 ) pOut->eKind = PREF_STATE;
      if( sqlite3StrICmp(zCol,"SQLCODE")==0 ) pOut->eKind = PREF_CODE;
      if( sqlite3StrICmp(zCol,"SQLERRM")==0 ) pOut->eKind = PREF_MSG;
      if( pOut->eKind!=PREF_VAR ) return 1;
    }
  }
  return 0;
}
int sqlite3ProcHasVar(Parse *pParse, const char *zCol){
  ProcRef x;
  /* The columns of a FOR row give way to the columns of a table, because
  ** the two often have the same names.  Declared variables do not. */
  return procFindRef(pParse->pProcBind, 0, zCol, &x) && x.eKind==PREF_VAR;
}
/*
** If zTab.zCol is a routine variable, then change pExpr into a bound
** parameter and return 1.  Return 0 if it is not a variable.
*/
int sqlite3ProcResolveVar(
  Parse *pParse, const char *zTab, const char *zCol, Expr *pExpr
){
  ProcBind *pB = pParse->pProcBind;
  sqlite3 *db = pParse->db;
  ProcRef x;
  int i;
  if( !procFindRef(pB, zTab, zCol, &x) ) return 0;
  for(i=0; i<pB->nRef; i++){
    if( pB->aRef[i].eKind==x.eKind && pB->aRef[i].iFor==x.iFor
     && pB->aRef[i].iCol==x.iCol ) break;
  }
  if( i==pB->nRef ){
    if( i>=db->aLimit[SQLITE_LIMIT_VARIABLE_NUMBER] ){
      sqlite3ErrorMsg(pParse, "too many SQL variables");
      return 1;
    }
    if( pB->nRef>=pB->nAlloc ){
      int nNew = pB->nAlloc*2 + 4;
      ProcRef *aNew = sqlite3_realloc64(pB->aRef, nNew*sizeof(ProcRef));
      if( aNew==0 ){
        sqlite3OomFault(db);
        return 1;
      }
      pB->aRef = aNew;
      pB->nAlloc = nNew;
    }
    pB->aRef[pB->nRef++] = x;
    pParse->nVar = (ynVar)pB->nRef;
  }
  if( !ExprHasProperty(pExpr, EP_TokenOnly|EP_Leaf) ){
    sqlite3ExprDelete(db, pExpr->pLeft);
    pExpr->pLeft = 0;
    sqlite3ExprDelete(db, pExpr->pRight);
    pExpr->pRight = 0;
  }
  ExprSetProperty(pExpr, EP_Leaf);
  ExprClearProperty(pExpr, EP_DblQuoted|EP_Quoted|EP_CanBeNull);
  memset(&pExpr->y, 0, sizeof(pExpr->y));
  pExpr->op = TK_VARIABLE;
  pExpr->affExpr = 0;
  pExpr->iTable = 0;
  pExpr->iColumn = (ynVar)(i+1);
  pExpr->u.zToken = (char*)"?";
  return 1;
}

/***************************************************************************
** Routine cache
***************************************************************************/
static ProcDb *procDb(sqlite3 *db){
  if( db->pProc==0 ){
    db->pProc = sqlite3_malloc64(sizeof(ProcDb));
    if( db->pProc ){
      memset(db->pProc, 0, sizeof(ProcDb));
      sqlite3HashInit(&db->pProc->hRoutine);
    }
  }
  return db->pProc;
}
/* Free everything that is cached.  Called when the connection is closed. */
void sqlite3ProcClose(sqlite3 *db){
  ProcDb *pD = db->pProc;
  HashElem *pE;
  if( pD==0 ) return;
  db->pProc = 0;
  for(pE=sqliteHashFirst(&pD->hRoutine); pE; pE=sqliteHashNext(pE)){
    procUnref(sqliteHashData(pE));
  }
  sqlite3HashClear(&pD->hRoutine);
  while( pD->pLookup ){
    ProcLookup *pL = pD->pLookup;
    pD->pLookup = pL->pNext;
    sqlite3_finalize(pL->pStmt);
    sqlite3_free(pL);
  }
  procSpoolFreeList(pD->pPending);
  sqlite3_free(pD);
}
/* Prepare a statement for internal use.  It is hidden from the application. */
static int procPrepareInternal(
  sqlite3 *db, const char *z, u32 mFlags, sqlite3_stmt **pp
){
  int rc = sqlite3_prepare_v3(db, z, -1, mFlags, pp, 0);
  if( rc==SQLITE_OK && *pp ) ((Vdbe*)*pp)->bProcStmt = 1;
  return rc;
}
/*
** Look for a routine in one database.  The source text is read from the
** sys_routines table each time and compared with the cached version.  This
** is cheap, and it is always right, even after a ROLLBACK or a change that
** was made by another process.
**
** *ppR is NULL if there is no such routine.  The caller has to call
** procUnref() on the result.
*/
static int procLoadFrom(
  sqlite3 *db, int iDb, const char *zName, int bFunc,
  ProcRoutine **ppR, char **pzErr
){
  const char *zDb = db->aDb[iDb].zDbSName;
  ProcDb *pD = procDb(db);
  ProcLookup *pL;
  Table *pTab;
  int rc;
  int nTry = 0;
  *ppR = 0;
  if( pD==0 ) return SQLITE_NOMEM_BKPT;
  if( db->aDb[iDb].pBt==0 ) return SQLITE_OK;
  pTab = sqlite3FindTable(db, PROC_TABLE, zDb);
  if( pTab==0 || !IsOrdinaryTable(pTab) ) return SQLITE_OK;
  for(pL=pD->pLookup; pL && sqlite3StrICmp(pL->zDb, zDb); pL=pL->pNext){}
  if( pL==0 ){
    i64 n = strlen(zDb)+1;
    pL = sqlite3_malloc64(sizeof(*pL)+n);
    if( pL==0 ) return SQLITE_NOMEM_BKPT;
    memset(pL, 0, sizeof(*pL));
    pL->zDb = (char*)&pL[1];
    memcpy(pL->zDb, zDb, n);
    pL->pNext = pD->pLookup;
    pD->pLookup = pL;
  }
  do{
    if( pL->pStmt==0 ){
      char *z = sqlite3_mprintf(
         "SELECT sql FROM \"%w\"." PROC_TABLE " WHERE kind=?1 AND name=?2",
         zDb);
      if( z==0 ) return SQLITE_NOMEM_BKPT;
      rc = procPrepareInternal(db, z, SQLITE_PREPARE_PERSISTENT, &pL->pStmt);
      sqlite3_free(z);
      if( rc ){
        *pzErr = sqlite3_mprintf("%s", sqlite3_errmsg(db));
        return rc;
      }
    }
    sqlite3_bind_text(pL->pStmt, 1, bFunc ? "function" : "procedure", -1,
                      SQLITE_STATIC);
    sqlite3_bind_text(pL->pStmt, 2, zName, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(pL->pStmt);
    if( rc!=SQLITE_SCHEMA ) break;
    sqlite3_finalize(pL->pStmt);
    pL->pStmt = 0;
  }while( nTry++<SQLITE_MAX_SCHEMA_RETRY );
  if( rc==SQLITE_ROW ){
    const char *zSql = (const char*)sqlite3_column_text(pL->pStmt, 0);
    char *zKey = sqlite3_mprintf("%c:%s:%s", bFunc?'f':'p', zDb, zName);
    rc = SQLITE_OK;
    if( zSql==0 || zKey==0 ){
      sqlite3_free(zKey);
      rc = db->mallocFailed || zKey==0 ? SQLITE_NOMEM_BKPT : SQLITE_CORRUPT_BKPT;
    }else{
      ProcRoutine *pR = sqlite3HashFind(&pD->hRoutine, zKey);
      if( pR && strcmp(pR->zSql, zSql)==0 ){
        sqlite3_free(zKey);
      }else{
        ProcParser s;
        ProcRoutine *pOld;
        pR = procParse(db, zSql, strlen(zSql), &s);
        if( pR && (pR->bFunc!=(u8)bFunc
                   || sqlite3StrICmp(pR->zName, zName)!=0) ){
          procUnref(pR);
          pR = 0;
          s.rc = SQLITE_CORRUPT_BKPT;
          s.zErr = sqlite3_mprintf("malformed routine: %s", zName);
        }
        if( pR==0 ){
          *pzErr = s.zErr;
          rc = s.rc;
          sqlite3_free(zKey);
        }else{
          pR->zKey = zKey;
          pR->zDb = sqlite3_mprintf("%s", zDb);
          /* The key belongs to the routine, so remove the old one first */
          pOld = sqlite3HashInsert(&pD->hRoutine, zKey, 0);
          procUnref(pOld);
          if( pR->zDb==0 || sqlite3HashInsert(&pD->hRoutine, zKey, pR)==pR ){
            procUnref(pR);
            pR = 0;
            rc = SQLITE_NOMEM_BKPT;
          }
        }
      }
      if( pR ){
        pR->nRef++;
        *ppR = pR;
      }
    }
    sqlite3_reset(pL->pStmt);
  }else{
    if( rc!=SQLITE_DONE ){
      *pzErr = sqlite3_mprintf("%s", sqlite3_errmsg(db));
      sqlite3_reset(pL->pStmt);
    }else{
      rc = sqlite3_reset(pL->pStmt);
    }
  }
  return rc;
}
/* Find a routine by name: TEMP first, then main, then attached databases */
static int procLoad(
  sqlite3 *db, const char *zDb, const char *zName, int bFunc,
  ProcRoutine **ppR, char **pzErr
){
  int i, rc;
  *ppR = 0;
  if( (db->mDbFlags & DBFLAG_SchemaKnownOk)==0 && db->init.busy==0 ){
    char *zErr = 0;
    sqlite3BtreeEnterAll(db);
    rc = sqlite3Init(db, &zErr);
    sqlite3BtreeLeaveAll(db);
    if( rc ){
      *pzErr = sqlite3_mprintf("%s", zErr ? zErr : sqlite3ErrStr(rc));
      sqlite3DbFree(db, zErr);
      return rc;
    }
  }
  for(i=OMIT_TEMPDB; i<db->nDb; i++){
    int j = i<2 ? i^1 : i;
    if( zDb && !sqlite3DbIsNamed(db, j, zDb) ) continue;
    rc = procLoadFrom(db, j, zName, bFunc, ppR, pzErr);
    if( rc || *ppR ) return rc;
  }
  return SQLITE_OK;
}

/***************************************************************************
** Savepoints.  These work like OP_Savepoint, but they can be used while the
** CALL statement is active.
***************************************************************************/
static int procSpBegin(sqlite3 *db){
  Savepoint *pNew;
  int rc;
  assert( db->autoCommit==0 );
#ifndef SQLITE_OMIT_VIRTUALTABLE
  rc = sqlite3VtabSavepoint(db, SAVEPOINT_BEGIN, db->nStatement+db->nSavepoint);
  if( rc ) return rc;
#endif
  pNew = sqlite3DbMallocRawNN(db, sizeof(Savepoint)+1);
  if( pNew==0 ) return SQLITE_NOMEM_BKPT;
  pNew->zName = (char*)&pNew[1];
  pNew->zName[0] = 0;
  pNew->pNext = db->pSavepoint;
  pNew->nDeferredCons = db->nDeferredCons;
  pNew->nDeferredImmCons = db->nDeferredImmCons;
  db->pSavepoint = pNew;
  db->nSavepoint++;
  return SQLITE_OK;
}
/* Release or roll back to savepoint number iSp.  All newer ones go away. */
static int procSpEnd(sqlite3 *db, int iSp, int op){
  int rc = SQLITE_OK;
  int ii;
  int isSchemaChange = 0;
  int nKeep = op==SAVEPOINT_ROLLBACK ? iSp+1 : iSp;
  assert( iSp<db->nSavepoint && iSp>=0 );
  if( op==SAVEPOINT_ROLLBACK ){
    isSchemaChange = (db->mDbFlags & DBFLAG_SchemaChange)!=0;
    for(ii=0; ii<db->nDb && rc==SQLITE_OK; ii++){
      rc = sqlite3BtreeTripAllCursors(db->aDb[ii].pBt, SQLITE_ABORT_ROLLBACK,
                                      isSchemaChange==0);
    }
  }
  for(ii=0; ii<db->nDb && rc==SQLITE_OK; ii++){
    rc = sqlite3BtreeSavepoint(db->aDb[ii].pBt, op, iSp);
  }
  if( isSchemaChange ){
    sqlite3ExpirePreparedStatements(db, 0);
    sqlite3ResetAllSchemasOfConnection(db);
    db->mDbFlags |= DBFLAG_SchemaChange;
  }
  while( db->nSavepoint>nKeep ){
    Savepoint *pTmp = db->pSavepoint;
    db->pSavepoint = pTmp->pNext;
    sqlite3DbFree(db, pTmp);
    db->nSavepoint--;
  }
  if( op==SAVEPOINT_ROLLBACK ){
    db->nDeferredCons = db->pSavepoint->nDeferredCons;
    db->nDeferredImmCons = db->pSavepoint->nDeferredImmCons;
  }
#ifndef SQLITE_OMIT_VIRTUALTABLE
  if( rc==SQLITE_OK ) rc = sqlite3VtabSavepoint(db, op, iSp);
#endif
  return rc;
}

/***************************************************************************
** Conditions
***************************************************************************/
static void procCondClear(ProcCond *p){
  sqlite3_free(p->zMsg);
  sqlite3_free(p->zWhere);
  memset(p, 0, sizeof(*p));
}
/* Choose an SQLSTATE for an SQLite result code */
static const char *procStateOf(int rc){
  switch( rc ){
    case SQLITE_CONSTRAINT_NOTNULL:    return "23502";
    case SQLITE_CONSTRAINT_FOREIGNKEY: return "23503";
    case SQLITE_CONSTRAINT_ROWID:
    case SQLITE_CONSTRAINT_PRIMARYKEY:
    case SQLITE_CONSTRAINT_UNIQUE:     return "23505";
    case SQLITE_CONSTRAINT_CHECK:      return "23514";
    case SQLITE_CONSTRAINT_TRIGGER:    return "45000";
  }
  switch( rc & 0xff ){
    case SQLITE_CONSTRAINT: return "23000";
    case SQLITE_ERROR:      return "42000";
    case SQLITE_READONLY:   return "25006";
    case SQLITE_TOOBIG:     return "22001";
    case SQLITE_MISMATCH:   return "22018";
    case SQLITE_AUTH:       return "42501";
    case SQLITE_NOMEM:      return "HY001";
  }
  return "HY000";
}
/* Record an error.  zMsg is from sqlite3_malloc() and becomes owned. */
static void procSetErr(ProcFrame *F, int rc, const char *zState, char *zMsg){
  ProcRun *pRun = F->pRun;
  procCondClear(&pRun->err);
  if( zMsg==0 || rc==SQLITE_IOERR_NOMEM ) rc = SQLITE_NOMEM_BKPT;
  pRun->err.rc = rc;
  pRun->err.zMsg = zMsg;
  memcpy(pRun->err.zState, zState ? zState : procStateOf(rc), 6);
  pRun->err.zWhere = sqlite3_mprintf("%s %s, line %d",
      F->pR->bFunc ? "function" : "procedure", F->pR->zName, F->iLine);
  switch( rc & 0xff ){
    case SQLITE_NOMEM: case SQLITE_IOERR: case SQLITE_CORRUPT:
    case SQLITE_INTERRUPT: case SQLITE_FULL: case SQLITE_NOTADB:
      pRun->bFatal = 1;
  }
  /* The whole transaction might have been rolled back, for example by
  ** INSERT OR ROLLBACK.  There is nothing to continue with. */
  if( pRun->db->nSavepoint<pRun->nMinSp ) pRun->bFatal = 1;
}
static void procSetDbErr(ProcFrame *F){
  sqlite3 *db = F->pRun->db;
  ProcDb *pD = db->pProc;
  int bFuncErr = pD && pD->bFuncErr;
  procSetErr(F, sqlite3_extended_errcode(db), bFuncErr ? pD->zFuncState : 0,
             sqlite3_mprintf("%s", sqlite3_errmsg(db)));
  if( bFuncErr ){
    /* The message says where it happened.  Keep the innermost location. */
    pD->bFuncErr = 0;
    F->pRun->err.bSignal = pD->bFuncSignal;
    sqlite3_free(F->pRun->err.zWhere);
    F->pRun->err.zWhere = 0;
  }
}
static void procSetRc(ProcFrame *F, int rc){
  procSetErr(F, rc, 0, sqlite3_mprintf("%s", sqlite3ErrStr(rc)));
}

/* Ending a savepoint has failed.  Nothing can handle that. */
static int procSpError(ProcFrame *F, int rc){
  procSetRc(F, rc);
  F->pRun->bFatal = 1;
  return FLOW_ERROR;
}

/* How well does a condition value match?  0 means not at all. */
static int procCondMatch(ProcCondVal *pC, ProcCond *pErr){
  int bWarn = memcmp(pErr->zState, "01", 2)==0;
  int bNot = memcmp(pErr->zState, "02", 2)==0;
  switch( pC->eType ){
    case PCOND_CODE:
      if( bWarn || bNot || pErr->bSignal ) return 0;
      if( pC->iCode==pErr->rc ) return 4;
      return pC->iCode==(pErr->rc & 0xff) ? 3 : 0;
    case PCOND_STATE:
      return strcmp(pC->zState, pErr->zState)==0 ? 2 : 0;
    case PCOND_WARNING:  return bWarn;
    case PCOND_NOTFOUND: return bNot;
    default:             return !bWarn && !bNot;
  }
}
static int procRunHandler(
  ProcFrame *F, ProcBlock *pBlock, ProcHandler *pH, ProcCond *pCond
){
  ProcBlock *pSave = F->pBlock;
  int eFlow;
  int nDepth = F->pRun->nDepth;
  /* The handlers of the block are not active while one of them runs */
  F->pBlock = pBlock->pParent;
  pCond->pPrev = F->pCond;
  F->pCond = pCond;
  eFlow = procExec(F, pH->pBody);
  F->pCond = pCond->pPrev;
  F->pBlock = pSave;
  F->pRun->nDepth = nDepth;
  procCondClear(pCond);
  return eFlow;
}
/*
** There is a condition in pRun->err.  Find a handler.
**
**   CONTINUE:   Run the handler now.  The caller goes on if FLOW_OK.
**   EXIT, UNDO: Return FLOW_UNWIND.  The block runs the handler.
**   none:       Return FLOW_ERROR, or FLOW_OK for NOT FOUND and warnings.
*/
static int procRaise(ProcFrame *F){
  ProcRun *pRun = F->pRun;
  ProcBlock *pB;
  if( pRun->bFatal ) return FLOW_ERROR;
  for(pB=F->pBlock; pB; pB=pB->pParent){
    ProcHandler *pH, *pBest = 0;
    int iBest = 0;
    for(pH=pB->pStmt->pHandler; pH; pH=pH->pNext){
      ProcCondVal *pC;
      for(pC=pH->pCond; pC; pC=pC->pNext){
        int iScore = procCondMatch(pC, &pRun->err);
        if( iScore>iBest ){
          iBest = iScore;
          pBest = pH;
        }
      }
    }
    if( pBest ){
      ProcCond c = pRun->err;
      memset(&pRun->err, 0, sizeof(pRun->err));
      if( pBest->eType==PHAND_CONTINUE ){
        return procRunHandler(F, pB, pBest, &c);
      }
      F->pUnwind = pB;
      F->pUnwindH = pBest;
      procCondClear(&F->sUnwind);
      F->sUnwind = c;
      return FLOW_UNWIND;
    }
  }
  if( pRun->err.zState[0]=='0'
   && (pRun->err.zState[1]=='1' || pRun->err.zState[1]=='2') ){
    procCondClear(&pRun->err);
    return FLOW_OK;
  }
  return FLOW_ERROR;
}

/***************************************************************************
** Running embedded SQL
***************************************************************************/
static int procBindAll(ProcFrame *F, ProcCache *pC){
  int i;
  int rc = SQLITE_OK;
  for(i=0; i<pC->b.nRef && rc==SQLITE_OK; i++){
    ProcRef *pRef = &pC->b.aRef[i];
    switch( pRef->eKind ){
      case PREF_VAR:
        rc = sqlite3_bind_value(pC->pStmt, i+1, F->pInst->apVar[pRef->iCol]);
        break;
      case PREF_FOR: {
        ProcSpool *pSpool = F->pInst->apFor[pRef->iFor];
        rc = sqlite3_bind_value(pC->pStmt, i+1, &pSpool->aMem[pRef->iCol]);
        break;
      }
      case PREF_STATE:
        rc = sqlite3_bind_text(pC->pStmt, i+1,
               F->pCond ? F->pCond->zState : "00000", -1, SQLITE_TRANSIENT);
        break;
      case PREF_CODE:
        rc = sqlite3_bind_int(pC->pStmt, i+1, F->pCond ? F->pCond->rc : 0);
        break;
      default:
        rc = sqlite3_bind_text(pC->pStmt, i+1,
               F->pCond ? F->pCond->zMsg : "", -1, SQLITE_TRANSIENT);
        break;
    }
  }
  return rc;
}
/*
** Compile if needed, bind the variables, and take the first step.  Return
** SQLITE_ROW or SQLITE_DONE.  For any other value, the error has been
** recorded and the statement has been reset.
*/
static int procStart(ProcFrame *F, ProcSql *pSql, sqlite3_stmt **ppStmt){
  sqlite3 *db = F->pRun->db;
  ProcCache *pC = &F->pInst->aCache[pSql->iSql];
  int nTry = 0;
  int bExpired;
  int rc;
  F->iLine = pSql->iLine;
  *ppStmt = 0;
  while( 1 ){
    if( pC->pStmt==0 ){
      pC->b.pInst = F->pInst;
      pC->b.pScope = pSql->pScope;
      pC->b.nRef = 0;
      pC->b.bSyntax = 0;
      db->pProcBind = &pC->b;
      rc = procPrepareInternal(db, pSql->z,
             SQLITE_PREPARE_PERSISTENT|SQLITE_PREPARE_FROM_DDL, &pC->pStmt);
      db->pProcBind = 0;
      if( rc ){
        procSetDbErr(F);
        return rc;
      }
      if( pC->pStmt==0 ){
        procSetErr(F, SQLITE_ERROR, 0, sqlite3_mprintf("empty statement"));
        return SQLITE_ERROR;
      }
      if( F->pRun->bFunc && !sqlite3_stmt_readonly(pC->pStmt) ){
        procSetErr(F, SQLITE_ERROR, 0,
           sqlite3_mprintf("a function cannot modify the database"));
        return SQLITE_ERROR;
      }
    }
    bExpired = ((Vdbe*)pC->pStmt)->expired;
    rc = procBindAll(F, pC);
    if( rc ){
      procSetDbErr(F);
      return rc;
    }
    if( ((Vdbe*)pC->pStmt)->expired==1 && bExpired==0 ){
      /* The new values might allow for a better query plan, and so the
      ** statement asks to be compiled again.  Do not do that each time. */
      ((Vdbe*)pC->pStmt)->expired = 0;
    }
    if( db->pProc ) db->pProc->bFuncErr = 0;
    rc = sqlite3_step(pC->pStmt);
    if( rc==SQLITE_ROW || rc==SQLITE_DONE ){
      *ppStmt = pC->pStmt;
      return rc;
    }
    if( rc!=SQLITE_SCHEMA || nTry++>=SQLITE_MAX_SCHEMA_RETRY ) break;
    sqlite3_finalize(pC->pStmt);
    pC->pStmt = 0;
  }
  procSetDbErr(F);
  sqlite3_reset(pC->pStmt);
  return rc;
}
/* Copy a value.  The copy does not depend on any statement. */
static int procCopy(sqlite3_value *pTo, sqlite3_value *pFrom, char aff){
  int rc = sqlite3VdbeMemCopy(pTo, pFrom);
  if( rc==SQLITE_OK ) rc = sqlite3VdbeMemMakeWriteable(pTo);
  if( rc==SQLITE_OK && aff>SQLITE_AFF_BLOB ){
    sqlite3ValueApplyAffinity(pTo, aff, ENC(pTo->db));
  }
  return rc;
}
/* Evaluate an expression.  Return FLOW_OK, or the result of procRaise().
** *pbOk is set to 1 if there is a value. */
static int procEval(
  ProcFrame *F, ProcSql *pSql, char aff, sqlite3_value *pOut, int *pbOk
){
  sqlite3_stmt *pStmt;
  int rc = procStart(F, pSql, &pStmt);
  *pbOk = 0;
  if( rc==SQLITE_ROW ){
    rc = procCopy(pOut, sqlite3_column_value(pStmt, 0), aff);
    sqlite3_reset(pStmt);
    if( rc ){
      procSetRc(F, rc);
      return FLOW_ERROR;
    }
    *pbOk = 1;
    return FLOW_OK;
  }
  if( rc==SQLITE_DONE ){
    sqlite3_reset(pStmt);
    procSetErr(F, SQLITE_ERROR, 0, sqlite3_mprintf("expression has no value"));
  }
  return procRaise(F);
}
/* Evaluate a condition.  *pbTrue is -1 after an error that was handled. */
static int procTest(ProcFrame *F, ProcSql *pSql, int *pbTrue){
  sqlite3_stmt *pStmt;
  int rc = procStart(F, pSql, &pStmt);
  *pbTrue = -1;
  if( rc==SQLITE_ROW ){
    *pbTrue = sqlite3VdbeBooleanValue(sqlite3_column_value(pStmt,0), 0);
    sqlite3_reset(pStmt);
    return FLOW_OK;
  }
  if( rc==SQLITE_DONE ){
    sqlite3_reset(pStmt);
    *pbTrue = 0;
    return FLOW_OK;
  }
  return procRaise(F);
}
/* Run the rest of a query and put all rows into a new spool.  rc is the
** result of the first step.  Return 0 after an error. */
static ProcSpool *procCollect(ProcFrame *F, sqlite3_stmt *pStmt, int rc){
  sqlite3 *db = F->pRun->db;
  int nCol = sqlite3_column_count(pStmt);
  ProcSpool *pNew = procSpoolNew(db, nCol);
  sqlite3_value **apVal = sqlite3_malloc64(sizeof(sqlite3_value*)*(nCol+1));
  int i;
  int rc2 = SQLITE_OK;
  if( pNew==0 || apVal==0 ) rc2 = SQLITE_NOMEM_BKPT;
  for(i=0; i<nCol && rc2==SQLITE_OK; i++){
    pNew->azName[i] = sqlite3_mprintf("%s", sqlite3_column_name(pStmt, i));
    if( pNew->azName[i]==0 ) rc2 = SQLITE_NOMEM_BKPT;
  }
  while( rc2==SQLITE_OK && rc==SQLITE_ROW ){
    for(i=0; i<nCol; i++) apVal[i] = sqlite3_column_value(pStmt, i);
    rc2 = procSpoolAdd(pNew, apVal);
    if( rc2==SQLITE_OK ) rc = sqlite3_step(pStmt);
  }
  sqlite3_free(apVal);
  if( rc2 ){
    procSetRc(F, rc2);
  }else if( rc!=SQLITE_DONE ){
    procSetDbErr(F);
  }
  sqlite3_reset(pStmt);
  if( rc2 || rc!=SQLITE_DONE ){
    procSpoolFree(pNew);
    return 0;
  }
  return pNew;
}
static void procAddResult(ProcRun *pRun, ProcSpool *pNew){
  if( pRun->pLast ){
    pRun->pLast->pNext = pNew;
  }else{
    pRun->pFirst = pNew;
  }
  pRun->pLast = pNew;
}
/* Assign a row to the variables of an INTO clause */
static int procAssignRow(ProcFrame *F, ProcArg *pArg, int nCol, Mem *aMem){
  int n = 0;
  ProcArg *pA;
  int i, rc = SQLITE_OK;
  for(pA=pArg; pA; pA=pA->pNext) n++;
  if( n!=nCol ){
    procSetErr(F, SQLITE_ERROR, "21S01", sqlite3_mprintf(
       "%d columns but %d variables", nCol, n));
    return procRaise(F);
  }
  for(i=0, pA=pArg; i<nCol && rc==SQLITE_OK; i++, pA=pA->pNext){
    rc = procCopy(F->pInst->apVar[pA->pVar->iSlot], &aMem[i], pA->pVar->aff);
  }
  if( rc ){
    procSetRc(F, rc);
    return FLOW_ERROR;
  }
  return FLOW_OK;
}
static int procNotFound(ProcFrame *F){
  procSetErr(F, SQLITE_ERROR, "02000", sqlite3_mprintf("no data"));
  return procRaise(F);
}
static int procExecSql(ProcFrame *F, ProcStmt *pS){
  sqlite3 *db = F->pRun->db;
  sqlite3_stmt *pStmt;
  int iSp = -1;
  int rc, eFlow = FLOW_OK;
  if( pS->pArg && pS->bDml ){
    /* INSERT ... RETURNING ... INTO is undone if it gives two rows */
    rc = procSpBegin(db);
    if( rc ){ procSetRc(F, rc); return FLOW_ERROR; }
    iSp = db->nSavepoint-1;
  }
  rc = procStart(F, pS->pSql, &pStmt);
  if( rc==SQLITE_ROW || rc==SQLITE_DONE ){
    if( pS->pArg ){
      ProcSpool *pRow = 0;
      int bMany = 0;
      if( pS->bDml ){
        pRow = procCollect(F, pStmt, rc);
      }else if( rc==SQLITE_ROW ){
        /* Do not read more than two rows */
        int nCol = sqlite3_column_count(pStmt);
        int i;
        pRow = procSpoolNew(db, nCol);
        if( pRow==0 ){
          procSetRc(F, SQLITE_NOMEM_BKPT);
        }else{
          int rc2 = SQLITE_OK;
          for(i=0; i<nCol && rc2==SQLITE_OK; i++){
            rc2 = procCopy(&pRow->aMem[i], sqlite3_column_value(pStmt,i), 0);
          }
          rc = rc2 ? SQLITE_DONE : sqlite3_step(pStmt);
          if( rc2 ){
            procSetRc(F, rc2);
          }else if( rc==SQLITE_ROW ){
            bMany = 1;
          }else if( rc!=SQLITE_DONE ){
            procSetDbErr(F);
          }
        }
        sqlite3_reset(pStmt);
      }else{
        sqlite3_reset(pStmt);
        eFlow = procNotFound(F);
        goto sql_done;
      }
      if( F->pRun->err.rc==0 && pS->bDml ){
        if( pRow->nRow==0 ){
          procSpoolFree(pRow);
          eFlow = procNotFound(F);
          goto sql_done;
        }
        bMany = pRow->nRow>1;
        rc = procSpoolNext(pRow);
        if( rc!=SQLITE_ROW ) procSetRc(F, rc);
      }
      if( F->pRun->err.rc==0 && bMany ){
        procSetErr(F, SQLITE_ERROR, "21000",
                   sqlite3_mprintf("INTO got more than one row"));
      }
      if( F->pRun->err.rc ){
        procSpoolFree(pRow);
        goto sql_error;
      }
      eFlow = procAssignRow(F, pS->pArg, pRow->nCol, pRow->aMem);
      procSpoolFree(pRow);
    }else if( sqlite3_column_count(pStmt)>0 ){
      ProcSpool *pNew = procCollect(F, pStmt, rc);
      if( pNew==0 ) goto sql_error;
      procAddResult(F->pRun, pNew);
    }else{
      sqlite3_reset(pStmt);
    }
  }else{
    goto sql_error;
  }
sql_done:
  if( iSp>=0 && db->nSavepoint>iSp && eFlow!=FLOW_ERROR ){
    rc = procSpEnd(db, iSp, SAVEPOINT_RELEASE);
    if( rc ) return procSpError(F, rc);
  }
  return eFlow;

sql_error:
  if( iSp>=0 && !F->pRun->bFatal ){
    rc = procSpEnd(db, iSp, SAVEPOINT_ROLLBACK);
    if( rc==SQLITE_OK ) rc = procSpEnd(db, iSp, SAVEPOINT_RELEASE);
    if( rc ) return procSpError(F, rc);
  }
  return procRaise(F);
}

/***************************************************************************
** Calling a routine
***************************************************************************/
static ProcInst *procInstNew(sqlite3 *db, ProcRoutine *pR){
  ProcInst *pI;
  i64 nByte;
  int i;
  if( pR->pFree ){
    pI = pR->pFree;
    pR->pFree = pI->pNext;
    pI->pNext = 0;
    return pI;
  }
  nByte = ROUND8(sizeof(ProcInst)) + sizeof(ProcCache)*(i64)pR->nSql
        + sizeof(void*)*((i64)pR->nVar + pR->nCur + 2*(i64)pR->nFor);
  pI = sqlite3_malloc64(nByte);
  if( pI==0 ) return 0;
  memset(pI, 0, nByte);
  pI->pR = pR;
  pI->aCache = (ProcCache*)((u8*)pI + ROUND8(sizeof(ProcInst)));
  pI->apVar = (sqlite3_value**)&pI->aCache[pR->nSql];
  pI->apCur = (ProcSpool**)&pI->apVar[pR->nVar];
  pI->apFor = &pI->apCur[pR->nCur];
  pI->azForSig = (char**)&pI->apFor[pR->nFor];
  for(i=0; i<pR->nVar; i++){
    pI->apVar[i] = sqlite3ValueNew(db);
    if( pI->apVar[i]==0 ){
      procInstFree(pI);
      return 0;
    }
  }
  return pI;
}
static void procInstDone(ProcInst *pI){
  int i;
  ProcRoutine *pR = pI->pR;
  for(i=0; i<pR->nVar; i++) sqlite3VdbeMemRelease(pI->apVar[i]);
  for(i=0; i<pR->nVar; i++) sqlite3VdbeMemSetNull(pI->apVar[i]);
  for(i=0; i<pR->nCur; i++){ procSpoolFree(pI->apCur[i]); pI->apCur[i] = 0; }
  for(i=0; i<pR->nFor; i++){ procSpoolFree(pI->apFor[i]); pI->apFor[i] = 0; }
  pI->pF = 0;
  pI->pNext = pR->pFree;
  pR->pFree = pI;
}
/*
** Run a routine.  apArg[i] is the value of argument i, or NULL if there is
** none.  apOut[i], if not NULL, receives the final value of parameter i.
** pRet receives the result of a function.
**
** Return FLOW_OK, or FLOW_ERROR with the error in pRun->err.  F0 is the
** calling frame or NULL.
*/
static int procCallRoutine(
  ProcRun *pRun, ProcRoutine *pR, int nArg,
  sqlite3_value **apArg, sqlite3_value **apOut, sqlite3_value *pRet
){
  sqlite3 *db = pRun->db;
  ProcFrame F;
  ProcVar *pVar;
  int iSp = -1;
  int i, rc = SQLITE_OK;
  int eFlow = FLOW_OK;

  memset(&F, 0, sizeof(F));
  F.pRun = pRun;
  F.pR = pR;
  F.pRet = pRet;
  F.iLine = 1;
  if( pRun->nDepth>=SQLITE_MAX_PROC_DEPTH ){
    procSetErr(&F, SQLITE_ERROR, "54001",
               sqlite3_mprintf("routine calls nested too deep"));
    return FLOW_ERROR;
  }
  if( nArg>pR->nParam ){
    procSetErr(&F, SQLITE_ERROR, 0, sqlite3_mprintf(
      "%s() takes %d arguments but got %d", pR->zName, pR->nParam, nArg));
    return FLOW_ERROR;
  }
  F.pInst = procInstNew(db, pR);
  if( F.pInst==0 ){
    procSetRc(&F, SQLITE_NOMEM_BKPT);
    return FLOW_ERROR;
  }
  F.pInst->pF = &F;
  pR->nRef++;
  pRun->nDepth++;

  if( !pRun->bFunc ){
    rc = procSpBegin(db);
    if( rc ){
      procSetRc(&F, rc);
      eFlow = FLOW_ERROR;
    }else{
      iSp = db->nSavepoint-1;
    }
  }
  for(i=0, pVar=pR->pParam->pVar; pVar && eFlow==FLOW_OK; pVar=pVar->pNext, i++){
    sqlite3_value *pSlot = F.pInst->apVar[pVar->iSlot];
    if( pVar->eMode==PMODE_OUT ) continue;
    if( i<nArg && apArg[i] ){
      rc = procCopy(pSlot, apArg[i], pVar->aff);
      if( rc ){
        procSetRc(&F, rc);
        eFlow = FLOW_ERROR;
      }
    }else if( pVar->pDflt ){
      int bOk;
      eFlow = procEval(&F, pVar->pDflt, pVar->aff, pSlot, &bOk);
    }else{
      procSetErr(&F, SQLITE_ERROR, 0, sqlite3_mprintf(
        "missing argument \"%s\" for %s()", pVar->zName, pR->zName));
      eFlow = FLOW_ERROR;
    }
  }
  if( eFlow==FLOW_OK ) eFlow = procExec(&F, pR->pBody);
  if( eFlow==FLOW_RETURN ){
    eFlow = FLOW_OK;
  }else if( eFlow==FLOW_OK && pR->bFunc ){
    procSetErr(&F, SQLITE_ERROR, "2F005",
               sqlite3_mprintf("function %s ended without RETURN", pR->zName));
    eFlow = FLOW_ERROR;
  }
  if( eFlow==FLOW_OK && apOut ){
    for(i=0, pVar=pR->pParam->pVar; pVar; pVar=pVar->pNext, i++){
      if( apOut[i] && pVar->eMode!=PMODE_IN ){
        rc = procCopy(apOut[i], F.pInst->apVar[pVar->iSlot], 0);
        if( rc ){
          procSetRc(&F, rc);
          eFlow = FLOW_ERROR;
        }
      }
    }
  }
  if( iSp>=0 && db->nSavepoint>iSp && db->nSavepoint>=pRun->nMinSp ){
    rc = SQLITE_OK;
    if( eFlow!=FLOW_OK ) rc = procSpEnd(db, iSp, SAVEPOINT_ROLLBACK);
    if( rc==SQLITE_OK ) rc = procSpEnd(db, iSp, SAVEPOINT_RELEASE);
    if( rc ){
      procSetRc(&F, rc);
      pRun->bFatal = 1;
      eFlow = FLOW_ERROR;
    }
  }
  while( F.pSp ){
    ProcSavept *pX = F.pSp;
    F.pSp = pX->pNext;
    sqlite3_free(pX);
  }
  procCondClear(&F.sUnwind);
  pRun->nDepth--;
  procInstDone(F.pInst);
  procUnref(pR);
  assert( eFlow==FLOW_OK || pRun->err.rc!=0 );
  return eFlow==FLOW_OK ? FLOW_OK : FLOW_ERROR;
}
static int procExecCall(ProcFrame *F, ProcStmt *pS){
  ProcRun *pRun = F->pRun;
  sqlite3 *db = pRun->db;
  ProcRoutine *pR = 0;
  char *zErr = 0;
  int nArg = 0, i;
  int eFlow = FLOW_OK;
  ProcArg *pA;
  ProcVar *pVar;
  sqlite3_value **apArg;
  sqlite3_value **apOut;
  int rc;

  F->iLine = pS->iLine;
  rc = procLoad(db, pS->zDb, pS->zName, 0, &pR, &zErr);
  if( rc ){
    if( zErr ) procSetErr(F, rc, 0, zErr); else procSetRc(F, rc);
    return procRaise(F);
  }
  if( pR==0 ){
    procSetErr(F, SQLITE_ERROR, "42000",
               sqlite3_mprintf("no such procedure: %s", pS->zName));
    return procRaise(F);
  }
  for(pA=pS->pArg; pA; pA=pA->pNext) nArg++;
  if( nArg>pR->nParam ){
    procSetErr(F, SQLITE_ERROR, 0, sqlite3_mprintf(
      "%s() takes %d arguments but got %d", pR->zName, pR->nParam, nArg));
    procUnref(pR);
    return procRaise(F);
  }
  apArg = sqlite3_malloc64(sizeof(sqlite3_value*)*2*(i64)(pR->nParam+1));
  if( apArg==0 ){
    procUnref(pR);
    procSetRc(F, SQLITE_NOMEM_BKPT);
    return FLOW_ERROR;
  }
  memset(apArg, 0, sizeof(sqlite3_value*)*2*(i64)(pR->nParam+1));
  apOut = &apArg[pR->nParam+1];
  for(i=0, pA=pS->pArg, pVar=pR->pParam->pVar; pA; pA=pA->pNext, i++){
    int bOk = 0;
    if( pVar->eMode!=PMODE_IN ){
      if( pA->pVar==0 ){
        procSetErr(F, SQLITE_ERROR, 0, sqlite3_mprintf(
          "argument %d of %s() must be a variable", i+1, pR->zName));
        eFlow = procRaise(F);
        goto call_done;
      }
      apOut[i] = F->pInst->apVar[pA->pVar->iSlot];
    }
    if( pVar->eMode!=PMODE_OUT ){
      apArg[i] = sqlite3ValueNew(db);
      if( apArg[i]==0 ){
        procSetRc(F, SQLITE_NOMEM_BKPT);
        eFlow = FLOW_ERROR;
        goto call_done;
      }
      eFlow = procEval(F, pA->pExpr, 0, apArg[i], &bOk);
      if( !bOk ) goto call_done;
    }
    pVar = pVar->pNext;
  }
  eFlow = procCallRoutine(pRun, pR, nArg, apArg, apOut, 0);
  if( eFlow==FLOW_ERROR ){
    eFlow = procRaise(F);
  }else{
    /* The variables of the caller have types too */
    for(i=0, pA=pS->pArg; pA; pA=pA->pNext, i++){
      if( apOut[i] && pA->pVar->aff>SQLITE_AFF_BLOB ){
        sqlite3ValueApplyAffinity(apOut[i], pA->pVar->aff, ENC(db));
      }
    }
  }
call_done:
  for(i=0; i<pR->nParam; i++) sqlite3ValueFree(apArg[i]);
  sqlite3_free(apArg);
  procUnref(pR);
  return eFlow;
}

/***************************************************************************
** Interpreter
***************************************************************************/
static int procExecBlock(ProcFrame *F, ProcStmt *pS){
  sqlite3 *db = F->pRun->db;
  ProcBlock b;
  ProcCurDef *pCur;
  int eFlow, rc;
  b.pStmt = pS;
  b.pParent = F->pBlock;
  b.nSp0 = db->nSavepoint;
  b.iUndo = -1;
  if( pS->bUndo ){
    rc = procSpBegin(db);
    if( rc ){ procSetRc(F, rc); return FLOW_ERROR; }
    b.iUndo = db->nSavepoint-1;
  }
  F->pBlock = &b;
  eFlow = procExecList(F, pS->pBody);
  for(pCur=pS->pScope->pCur; pCur; pCur=pCur->pNext){
    procSpoolFree(F->pInst->apCur[pCur->iCur]);
    F->pInst->apCur[pCur->iCur] = 0;
  }
  if( eFlow==FLOW_UNWIND && F->pUnwind==&b ){
    ProcHandler *pH = F->pUnwindH;
    ProcCond c = F->sUnwind;
    memset(&F->sUnwind, 0, sizeof(F->sUnwind));
    F->pUnwind = 0;
    rc = SQLITE_OK;
    if( pH->eType==PHAND_UNDO ){
      rc = procSpEnd(db, b.iUndo, SAVEPOINT_ROLLBACK);
    }
    if( rc ){
      procCondClear(&c);
      procSetRc(F, rc);
      F->pRun->bFatal = 1;
      eFlow = FLOW_ERROR;
    }else{
      eFlow = procRunHandler(F, &b, pH, &c);
    }
  }
  F->pBlock = b.pParent;
  if( eFlow!=FLOW_ERROR && db->nSavepoint>b.nSp0 ){
    rc = procSpEnd(db, b.nSp0, SAVEPOINT_RELEASE);
    if( rc ) return procSpError(F, rc);
  }
  while( F->pSp && F->pSp->iLevel>=db->nSavepoint ){
    ProcSavept *pX = F->pSp;
    F->pSp = pX->pNext;
    sqlite3_free(pX);
  }
  if( eFlow==FLOW_LEAVE && F->iLabel==pS->iLabel ) eFlow = FLOW_OK;
  return eFlow;
}
/* SAVEPOINT, RELEASE and ROLLBACK TO */
static int procExecSavepoint(ProcFrame *F, ProcStmt *pS){
  sqlite3 *db = F->pRun->db;
  ProcSavept *pX;
  ProcBlock *pB;
  int rc;
  F->iLine = pS->iLine;
  if( pS->op==PS_SAVEPOINT ){
    i64 n = strlen(pS->zName)+1;
    pX = sqlite3_malloc64(sizeof(*pX)+n);
    rc = pX ? procSpBegin(db) : SQLITE_NOMEM_BKPT;
    if( rc ){
      sqlite3_free(pX);
      procSetRc(F, rc);
      return FLOW_ERROR;
    }
    pX->zName = (char*)&pX[1];
    memcpy(pX->zName, pS->zName, n);
    pX->iLevel = db->nSavepoint-1;
    pX->pNext = F->pSp;
    F->pSp = pX;
    return FLOW_OK;
  }
  for(pX=F->pSp; pX && sqlite3StrICmp(pX->zName,pS->zName); pX=pX->pNext){}
  if( pX==0 ){
    procSetErr(F, SQLITE_ERROR, "3B001",
               sqlite3_mprintf("no such savepoint: %s", pS->zName));
    return procRaise(F);
  }
  for(pB=F->pBlock; pB; pB=pB->pParent){
    if( pB->iUndo>pX->iLevel ){
      procSetErr(F, SQLITE_ERROR, "3B002", sqlite3_mprintf(
        "savepoint %s is outside of a block with an UNDO handler", pS->zName));
      return procRaise(F);
    }
  }
  rc = procSpEnd(db, pX->iLevel,
             pS->op==PS_RELEASE ? SAVEPOINT_RELEASE : SAVEPOINT_ROLLBACK);
  while( F->pSp && F->pSp->iLevel>=db->nSavepoint ){
    pX = F->pSp;
    F->pSp = pX->pNext;
    sqlite3_free(pX);
  }
  if( rc ){
    procSetRc(F, rc);
    F->pRun->bFatal = 1;
    return FLOW_ERROR;
  }
  return FLOW_OK;
}
static int procExecCase(ProcFrame *F, ProcStmt *pS){
  sqlite3 *db = F->pRun->db;
  sqlite3_value *pVal = 0, *pWhen = 0;
  ProcStmt *pX;
  int eFlow = FLOW_OK;
  int bOk;
  if( pS->pSql ){
    pVal = sqlite3ValueNew(db);
    pWhen = sqlite3ValueNew(db);
    if( pVal==0 || pWhen==0 ){
      procSetRc(F, SQLITE_NOMEM_BKPT);
      eFlow = FLOW_ERROR;
      goto case_done;
    }
    eFlow = procEval(F, pS->pSql, 0, pVal, &bOk);
    if( !bOk ) goto case_done;
  }
  for(pX=pS->pElse; pX; pX=pX->pNext){
    int bHit = 1;
    if( pX->pSql && pVal ){
      eFlow = procEval(F, pX->pSql, 0, pWhen, &bOk);
      if( !bOk ) goto case_done;
      bHit = sqlite3_value_type(pVal)!=SQLITE_NULL
          && sqlite3_value_type(pWhen)!=SQLITE_NULL
          && sqlite3MemCompare(pVal, pWhen, 0)==0;
    }else if( pX->pSql ){
      eFlow = procTest(F, pX->pSql, &bHit);
      if( bHit<0 ) goto case_done;
    }
    if( bHit ){
      eFlow = procExecList(F, pX->pBody);
      goto case_done;
    }
  }
  F->iLine = pS->iLine;
  procSetErr(F, SQLITE_ERROR, "20000",
             sqlite3_mprintf("no WHEN matched and CASE has no ELSE"));
  eFlow = procRaise(F);
case_done:
  sqlite3ValueFree(pVal);
  sqlite3ValueFree(pWhen);
  return eFlow;
}
/* Finalize all statements of an instance, so that names are looked up again */
static void procInstFlush(ProcInst *pI){
  int i;
  for(i=0; i<pI->pR->nSql; i++){
    sqlite3_finalize(pI->aCache[i].pStmt);
    pI->aCache[i].pStmt = 0;
  }
}
/* Handle the end of one pass through a loop.  Return true to stop. */
static int procLoopEnd(ProcFrame *F, ProcStmt *pS, int *peFlow){
  sqlite3 *db = F->pRun->db;
  if( *peFlow!=FLOW_OK ){
    if( *peFlow!=FLOW_LEAVE && *peFlow!=FLOW_ITERATE ) return 1;
    if( F->iLabel!=pS->iLabel ) return 1;
    if( *peFlow==FLOW_LEAVE ){
      *peFlow = FLOW_OK;
      return 1;
    }
    *peFlow = FLOW_OK;
  }
  if( AtomicLoad(&db->u1.isInterrupted) ){
    procSetRc(F, SQLITE_INTERRUPT);
    *peFlow = FLOW_ERROR;
    return 1;
  }
#ifndef SQLITE_OMIT_PROGRESS_CALLBACK
  /* An empty LOOP runs no SQL, so the progress handler is called here */
  if( pS->op==PS_LOOP && db->xProgress && db->xProgress(db->pProgressArg) ){
    procSetRc(F, SQLITE_INTERRUPT);
    *peFlow = FLOW_ERROR;
    return 1;
  }
#endif
  return 0;
}
static int procExecFor(ProcFrame *F, ProcStmt *pS){
  ProcInst *pI = F->pInst;
  int iFor = pS->pScope->iFor;
  sqlite3_stmt *pStmt;
  ProcSpool *pSpool;
  sqlite3_str *pSig;
  char *zSig;
  int i;
  int eFlow = FLOW_OK;
  int rc = procStart(F, pS->pSql, &pStmt);
  if( rc!=SQLITE_ROW && rc!=SQLITE_DONE ) return procRaise(F);
  pSpool = procCollect(F, pStmt, rc);
  if( pSpool==0 ) return procRaise(F);

  pSig = sqlite3_str_new(0);
  for(i=0; i<pSpool->nCol; i++){
    sqlite3_str_appendf(pSig, "%Q,", pSpool->azName[i]);
  }
  zSig = sqlite3_str_finish(pSig);
  if( zSig==0 ){
    procSpoolFree(pSpool);
    procSetRc(F, SQLITE_NOMEM_BKPT);
    return FLOW_ERROR;
  }
  if( pI->azForSig[iFor] && strcmp(pI->azForSig[iFor], zSig)!=0 ){
    procInstFlush(pI);
  }
  sqlite3_free(pI->azForSig[iFor]);
  pI->azForSig[iFor] = zSig;
  procSpoolFree(pI->apFor[iFor]);
  pI->apFor[iFor] = pSpool;
  while( (rc = procSpoolNext(pSpool))==SQLITE_ROW ){
    eFlow = procExecList(F, pS->pBody);
    if( procLoopEnd(F, pS, &eFlow) ) break;
  }
  pI->apFor[iFor] = 0;
  procSpoolFree(pSpool);
  if( rc!=SQLITE_ROW && rc!=SQLITE_DONE ){
    procSetRc(F, rc);
    return FLOW_ERROR;
  }
  return eFlow;
}
static int procExecSignal(ProcFrame *F, ProcStmt *pS){
  ProcCond c;
  int bOk;
  int eFlow;
  memset(&c, 0, sizeof(c));
  if( pS->op==PS_RESIGNAL && F->pCond ){
    c = *F->pCond;
    c.pPrev = 0;
    c.zMsg = sqlite3_mprintf("%s", F->pCond->zMsg);
    c.zWhere = F->pCond->zWhere ? sqlite3_mprintf("%s", F->pCond->zWhere) : 0;
  }
  if( pS->pCond ){
    memcpy(c.zState, pS->pCond->zState, 6);
    c.rc = memcmp(c.zState,"23",2)==0 ? SQLITE_CONSTRAINT : SQLITE_ERROR;
    c.bSignal = 1;
  }
  if( pS->pSql ){
    sqlite3_value *pVal = sqlite3ValueNew(F->pRun->db);
    if( pVal==0 ){
      procCondClear(&c);
      procSetRc(F, SQLITE_NOMEM_BKPT);
      return FLOW_ERROR;
    }
    eFlow = procEval(F, pS->pSql, SQLITE_AFF_TEXT, pVal, &bOk);
    if( !bOk ){
      sqlite3ValueFree(pVal);
      procCondClear(&c);
      return eFlow;
    }
    sqlite3_free(c.zMsg);
    c.zMsg = sqlite3_mprintf("%s", sqlite3_value_text(pVal));
    c.bSignal = 1;
    sqlite3ValueFree(pVal);
  }
  if( c.zMsg==0 ){
    c.zMsg = sqlite3_mprintf("unhandled condition: SQLSTATE %s", c.zState);
  }
  F->iLine = pS->iLine;
  procSetErr(F, c.rc, c.zState, c.zMsg);
  c.zMsg = 0;
  F->pRun->err.bSignal = c.bSignal;
  if( c.zWhere ){
    sqlite3_free(F->pRun->err.zWhere);
    F->pRun->err.zWhere = c.zWhere;
    c.zWhere = 0;
  }
  return procRaise(F);
}
static int procExec(ProcFrame *F, ProcStmt *pS){
  ProcRun *pRun = F->pRun;
  ProcInst *pI = F->pInst;
  int eFlow = FLOW_OK;
  int bOk;
  int rc;
  F->iLine = pS->iLine;
  switch( pS->op ){
    case PS_BLOCK:
      return procExecBlock(F, pS);
    case PS_SQL:
      return procExecSql(F, pS);
    case PS_CALL:
      return procExecCall(F, pS);
    case PS_FOR:
      return procExecFor(F, pS);
    case PS_CASE:
      return procExecCase(F, pS);
    case PS_SIGNAL:
    case PS_RESIGNAL:
      return procExecSignal(F, pS);
    case PS_SAVEPOINT:
    case PS_RELEASE:
    case PS_ROLLBACK:
      return procExecSavepoint(F, pS);
    case PS_DECLARE:
      if( pS->pSql==0 ){
        sqlite3VdbeMemSetNull(pI->apVar[pS->pVar->iSlot]);
        return FLOW_OK;
      }
      /* no break */ deliberate_fall_through
    case PS_SET:
      return procEval(F, pS->pSql, pS->pVar->aff,
                      pI->apVar[pS->pVar->iSlot], &bOk);
    case PS_IF:
      while( 1 ){
        eFlow = procTest(F, pS->pSql, &bOk);
        if( bOk<0 ) return eFlow;
        if( bOk ) return procExecList(F, pS->pBody);
        if( pS->pElse==0 ) return FLOW_OK;
        if( pS->pElse->op!=PS_IF ) return procExecList(F, pS->pElse);
        if( pS->pElse->pNext ) return procExecList(F, pS->pElse);
        pS = pS->pElse;
      }
    case PS_WHILE:
      while( 1 ){
        eFlow = procTest(F, pS->pSql, &bOk);
        if( bOk<=0 ) return eFlow;
        eFlow = procExecList(F, pS->pBody);
        if( procLoopEnd(F, pS, &eFlow) ) return eFlow;
      }
    case PS_REPEAT:
      while( 1 ){
        eFlow = procExecList(F, pS->pBody);
        if( procLoopEnd(F, pS, &eFlow) ) return eFlow;
        eFlow = procTest(F, pS->pSql, &bOk);
        if( bOk!=0 ) return eFlow;
      }
    case PS_LOOP:
      while( 1 ){
        eFlow = procExecList(F, pS->pBody);
        if( procLoopEnd(F, pS, &eFlow) ) return eFlow;
      }
    case PS_LEAVE:
      F->iLabel = pS->iLabel;
      return FLOW_LEAVE;
    case PS_ITERATE:
      F->iLabel = pS->iLabel;
      return FLOW_ITERATE;
    case PS_RETURN:
      if( pS->pSql ){
        eFlow = procEval(F, pS->pSql, F->pR->affRet, F->pRet, &bOk);
        if( !bOk ) return eFlow;
      }
      return FLOW_RETURN;
    case PS_OPEN: {
      sqlite3_stmt *pStmt;
      ProcSpool *pNew;
      if( pI->apCur[pS->pCur->iCur] ){
        procSetErr(F, SQLITE_ERROR, "24000", sqlite3_mprintf(
          "cursor %s is already open", pS->pCur->zName));
        return procRaise(F);
      }
      rc = procStart(F, pS->pCur->pSql, &pStmt);
      if( rc!=SQLITE_ROW && rc!=SQLITE_DONE ) return procRaise(F);
      pNew = procCollect(F, pStmt, rc);
      if( pNew==0 ) return procRaise(F);
      pI->apCur[pS->pCur->iCur] = pNew;
      return FLOW_OK;
    }
    case PS_FETCH:
    case PS_CLOSE: {
      ProcSpool *pCur = pI->apCur[pS->pCur->iCur];
      if( pCur==0 ){
        procSetErr(F, SQLITE_ERROR, "24000", sqlite3_mprintf(
          "cursor %s is not open", pS->pCur->zName));
        return procRaise(F);
      }
      if( pS->op==PS_CLOSE ){
        procSpoolFree(pCur);
        pI->apCur[pS->pCur->iCur] = 0;
        return FLOW_OK;
      }
      rc = procSpoolNext(pCur);
      if( rc==SQLITE_DONE ) return procNotFound(F);
      if( rc!=SQLITE_ROW ){
        procSetRc(F, rc);
        return FLOW_ERROR;
      }
      return procAssignRow(F, pS->pArg, pCur->nCol, pCur->aMem);
    }
  }
  assert( 0 );
  (void)pRun;
  return FLOW_OK;
}
static int procExecList(ProcFrame *F, ProcStmt *pS){
  int eFlow = FLOW_OK;
  while( pS && eFlow==FLOW_OK ){
    eFlow = procExec(F, pS);
    pS = pS->pNext;
  }
  return eFlow;
}

/* Turn the error of a run into a message for the application */
static char *procFinalMsg(ProcRun *pRun){
  char *z;
  if( pRun->err.bSignal || pRun->err.zWhere==0 ){
    z = pRun->err.zMsg;
    pRun->err.zMsg = 0;
  }else{
    z = sqlite3_mprintf("%s (%s)", pRun->err.zMsg, pRun->err.zWhere);
  }
  return z;
}

/***************************************************************************
** Stored functions
***************************************************************************/
static void procInvoke(sqlite3_context *pCtx, int nArg, sqlite3_value **apArg){
  sqlite3 *db = sqlite3_context_db_handle(pCtx);
  ProcFuncRef *pRef = (ProcFuncRef*)sqlite3_user_data(pCtx);
  ProcRoutine *pR;
  ProcDb *pD;
  ProcRun s;
  sqlite3_value *pRet;
  /* The routine is looked up once for each run of the outer statement */
  pR = sqlite3_get_auxdata(pCtx, -1-pRef->iId);
  if( pR==0 ){
    char *zErr = 0;
    int rc = procLoad(db, 0, pRef->zName, 1, &pR, &zErr);
    if( rc || pR==0 ){
      if( zErr==0 && rc==0 ){
        zErr = sqlite3_mprintf("no such function: %s", pRef->zName);
      }
      if( zErr ) sqlite3_result_error(pCtx, zErr, -1);
      if( rc ) sqlite3_result_error_code(pCtx, rc);
      sqlite3_free(zErr);
      return;
    }
    pR->nRef++;           /* One for the auxdata, one for this call */
    sqlite3_set_auxdata(pCtx, -1-pRef->iId, pR, procUnref);
  }else{
    pR->nRef++;
  }
  pD = procDb(db);
  pRet = sqlite3ValueNew(db);
  if( pD==0 || pRet==0 ){
    sqlite3ValueFree(pRet);
    procUnref(pR);
    sqlite3_result_error_nomem(pCtx);
    return;
  }
  memset(&s, 0, sizeof(s));
  s.db = db;
  s.bFunc = 1;
  s.nDepth = pD->nFuncDepth;
  s.nMinSp = db->nSavepoint;
  pD->nFuncDepth++;
  if( procCallRoutine(&s, pR, nArg, apArg, 0, pRet)==FLOW_OK ){
    sqlite3_result_value(pCtx, pRet);
  }else{
    char *z;
    if( (pD = db->pProc)!=0 ){
      pD->bFuncErr = 1;
      pD->bFuncSignal = s.err.bSignal;
      memcpy(pD->zFuncState, s.err.zState, 6);
    }
    z = procFinalMsg(&s);
    if( s.err.rc==SQLITE_NOMEM || z==0 ){
      sqlite3_result_error_nomem(pCtx);
    }else{
      sqlite3_result_error(pCtx, z, -1);
      sqlite3_result_error_code(pCtx, s.err.rc);
    }
    sqlite3_free(z);
  }
  if( db->pProc ) db->pProc->nFuncDepth--;
  procCondClear(&s.err);
  procSpoolFreeList(s.pFirst);
  sqlite3ValueFree(pRet);
  procUnref(pR);
}
/*
** The name resolver calls this if there is no function zName, or if the one
** that it found is a stored function (pDef).  Return the FuncDef to use, or
** NULL if there is no such function.  An error is left in pParse.
*/
FuncDef *sqlite3ProcFindFunction(
  Parse *pParse, const char *zName, int nArg, FuncDef *pDef
){
  sqlite3 *db = pParse->db;
  ProcRoutine *pR = 0;
  ProcVar *pVar;
  ProcFuncRef *pRef;
  char *zErr = 0;
  int nMin = 0, i, rc;
  int bDet;

  if( pDef && pDef->xSFunc!=procInvoke ) return pDef;
  rc = procLoad(db, 0, zName, 1, &pR, &zErr);
  if( rc ){
    sqlite3ErrorMsg(pParse, "%s", zErr ? zErr : sqlite3ErrStr(rc));
    sqlite3_free(zErr);
    pParse->rc = rc;
    return 0;
  }
  if( pR==0 ) return 0;
  for(i=0, pVar=pR->pParam->pVar; pVar; pVar=pVar->pNext){
    i++;
    if( pVar->pDflt==0 ) nMin = i;
  }
  if( nArg<nMin || nArg>pR->nParam ){
    sqlite3ErrorMsg(pParse,
         "wrong number of arguments to function %s()", pR->zName);
    procUnref(pR);
    return 0;
  }
  bDet = pR->bDeterministic;
  procUnref(pR);
  if( pDef && ((pDef->funcFlags & SQLITE_FUNC_CONSTANT)!=0)==bDet ) return pDef;
  if( pDef ){
    /* CREATE OR REPLACE changed DETERMINISTIC */
    if( bDet ){
      pDef->funcFlags |= SQLITE_FUNC_CONSTANT;
    }else{
      pDef->funcFlags &= ~(u32)SQLITE_FUNC_CONSTANT;
    }
    return pDef;
  }
  pRef = sqlite3_malloc64(sizeof(*pRef)+strlen(zName));
  if( pRef==0 ){
    sqlite3OomFault(db);
    return 0;
  }
  memcpy(pRef->zName, zName, strlen(zName)+1);
  pRef->iId = 0x10000000 + db->nProcFunc++;
  /* The body is read-only and it is compiled with the same restrictions as
  ** a view (SQLITE_PREPARE_FROM_DDL).  So a stored function cannot do more
  ** than a view can, and SQLITE_INNOCUOUS is right.  The destructor runs if
  ** this fails. */
  rc = sqlite3_create_function_v2(db, zName, -1,
        SQLITE_UTF8 | SQLITE_INNOCUOUS | (bDet ? SQLITE_DETERMINISTIC : 0),
        pRef, procInvoke, 0, 0, sqlite3_free);
  if( rc ){
    sqlite3ErrorMsg(pParse, "%s", sqlite3_errmsg(db));
    return 0;
  }
  return sqlite3FindFunction(db, zName, nArg, ENC(db), 0);
}
int sqlite3ProcIsStored(const FuncDef *pDef){
  return pDef->xSFunc==procInvoke;
}

/***************************************************************************
** Statements: CREATE, DROP, CALL and NEXT RESULT
***************************************************************************/
/* Values for P1 of OP_ProcExec */
#define PROC_CALL    0
#define PROC_CREATE  1
#define PROC_DROP    2
#define PROC_NEXT    3

/* Flags in the first byte of P4 for PROC_CREATE and PROC_DROP */
#define PDDL_FUNC    0x01
#define PDDL_REPLACE 0x02
#define PDDL_IFX     0x04     /* IF NOT EXISTS or IF EXISTS */

static void procCode(Parse *pParse, int op, int iArg, int nArg, char *zP4){
  Vdbe *v = sqlite3GetVdbe(pParse);
  int regOut, addr;
  if( v==0 || pParse->nErr ){
    sqlite3DbFree(pParse->db, zP4);
    return;
  }
  sqlite3MultiWrite(pParse);
  sqlite3MayAbort(pParse);
  regOut = ++pParse->nMem;
  sqlite3VdbeAddOp4(v, OP_ProcExec, op, iArg, regOut, zP4, P4_DYNAMIC);
  sqlite3VdbeChangeP5(v, (u16)nArg);
  if( op==PROC_CALL || op==PROC_NEXT ){
    addr = sqlite3VdbeAddOp3(v, OP_ProcRow, 0, 0, regOut);
    sqlite3VdbeGoto(v, addr);
    sqlite3VdbeJumpHere(v, addr);
  }
}
/* CALL name(args).  Called from the grammar. */
void sqlite3ProcCall(Parse *pParse, Token *pName1, Token *pName2, ExprList *pL){
  sqlite3 *db = pParse->db;
  char *zName, *zDb = 0, *zP4;
  int nArg = pL ? pL->nExpr : 0;
  int iArg = 0;
  if( pName2 && pName2->n>0 ){
    zDb = sqlite3NameFromToken(db, pName1);
    zName = sqlite3NameFromToken(db, pName2);
  }else{
    zName = sqlite3NameFromToken(db, pName1);
  }
  if( zName==0 || sqlite3GetVdbe(pParse)==0 ) goto call_end;
  if( nArg>db->aLimit[SQLITE_LIMIT_FUNCTION_ARG] ){
    sqlite3ErrorMsg(pParse, "too many arguments on procedure %s", zName);
    goto call_end;
  }
  if( nArg ){
    NameContext sNC;
    memset(&sNC, 0, sizeof(sNC));
    sNC.pParse = pParse;
    if( sqlite3ResolveExprListNames(&sNC, pL) ) goto call_end;
    iArg = pParse->nMem+1;
    pParse->nMem += nArg;
    sqlite3ExprCodeExprList(pParse, pL, iArg, 0, 0);
  }
  /* P4 is "schema\001name" or just "name" */
  zP4 = zDb ? sqlite3MPrintf(db, "%s\001%s", zDb, zName)
            : sqlite3MPrintf(db, "%s", zName);
  if( zP4 ) procCode(pParse, PROC_CALL, iArg, nArg, zP4);
call_end:
  sqlite3DbFree(db, zName);
  sqlite3DbFree(db, zDb);
  sqlite3ExprListDelete(db, pL);
}
/* Look for syntax errors in the embedded SQL.  Other errors, such as a
** missing table, are left for run time. */
static int procCheckSql(sqlite3 *db, ProcRoutine *pR, char **pzErr){
  ProcSql *pSql;
  for(pSql=pR->pSqlList; pSql; pSql=pSql->pNext){
    ProcBind b;
    sqlite3_stmt *pStmt = 0;
    int rc;
    memset(&b, 0, sizeof(b));
    b.pScope = pSql->pScope;
    db->pProcBind = &b;
    rc = sqlite3_prepare_v3(db, pSql->z, -1,
             SQLITE_PREPARE_FROM_DDL|SQLITE_PREPARE_DONT_LOG, &pStmt, 0);
    db->pProcBind = 0;
    sqlite3_free(b.aRef);
    sqlite3_finalize(pStmt);
    if( rc==SQLITE_NOMEM ) return rc;
    if( rc && b.bSyntax ){
      *pzErr = sqlite3_mprintf("%s (line %d)", sqlite3_errmsg(db),pSql->iLine);
      return rc;
    }
  }
  return SQLITE_OK;
}
/*
** Called at the start of sqlite3RunParser().  If zSql is one of
**
**     CREATE [OR REPLACE] [TEMP] PROCEDURE|FUNCTION ...
**     DROP PROCEDURE|FUNCTION [IF EXISTS] name
**     NEXT RESULT
**
** then generate code for it, set *pzTail to the end of the statement, and
** return 1.  Otherwise return 0.
*/
int sqlite3ProcStatement(Parse *pParse, const char *zSql, const char **pzTail){
  sqlite3 *db = pParse->db;
  const char *zEnd;
  const char *z, *zDone;
  int n, t, i;
  ProcParser s;

  /* This runs for every statement, so give up as early as possible */
  while( sqlite3Isspace(zSql[0]) ) zSql++;
  switch( zSql[0] ){
    case 'c': case 'C': case 'd': case 'D': case 'n': case 'N':
    case '-': case '/': break;
    default: return 0;
  }
  zEnd = zSql + strlen(zSql);
  z = procToken(zSql, zEnd, &n, &t);

  if( procIs(z,n,"CREATE") ){
    const char *zBegin = z;
    ProcRoutine *pR;
    char *zErr = 0;
    char *zP4;
    int rc;
    for(i=0; i<4; i++){
      z = procToken(z+n, zEnd, &n, &t);
      if( procIs(z,n,"PROCEDURE") || procIs(z,n,"FUNCTION") ) break;
      if( !procIs(z,n,"OR") && !procIs(z,n,"REPLACE")
       && !procIs(z,n,"TEMP") && !procIs(z,n,"TEMPORARY") ) return 0;
    }
    if( i==4 ) return 0;
    zDone = sqlite3ProcEnd(zBegin);
    if( zDone==0 ) zDone = zEnd;
    *pzTail = zDone[0]==';' ? zDone+1 : zDone;
    if( zDone-zBegin>db->aLimit[SQLITE_LIMIT_SQL_LENGTH] ){
      pParse->rc = SQLITE_TOOBIG;
      sqlite3ParseErrorIncr(pParse);
      return 1;
    }
    pR = procParse(db, zBegin, zDone-zBegin, &s);
    rc = s.rc;
    zErr = s.zErr;
    if( pR ) rc = procCheckSql(db, pR, &zErr);
    if( rc==SQLITE_OK && pR->bFunc ){
      FuncDef *pDef = sqlite3FindFunction(db, pR->zName, -2, ENC(db), 0);
      if( pDef && pDef->xSFunc!=procInvoke ){
        rc = SQLITE_ERROR;
        zErr = sqlite3_mprintf("there is already a built-in or "
                      "application-defined function named %s", pR->zName);
      }
    }
    if( rc==SQLITE_OK && s.bTemp && s.zSchema ){
      rc = SQLITE_ERROR;
      zErr = sqlite3_mprintf("temporary routine name must be unqualified");
    }
    if( rc ){
      sqlite3ErrorMsg(pParse, "%s", zErr ? zErr : sqlite3ErrStr(rc));
      pParse->rc = rc;
    }else{
      const char *zS = s.bTemp ? "temp" : s.zSchema ? s.zSchema : "main";
      int m = 0x40 | (pR->bFunc ? PDDL_FUNC : 0)
            | (s.bReplace ? PDDL_REPLACE : 0) | (s.bIfNot ? PDDL_IFX : 0);
      zP4 = sqlite3MPrintf(db, "%c%s\001%s\001%s", m, zS, pR->zName, pR->zSql);
      if( zP4 ) procCode(pParse, PROC_CREATE, 0, 0, zP4);
    }
    sqlite3_free(zErr);
    procUnref(pR);
  }else if( procIs(z,n,"DROP") ){
    int m = 0x40;
    char *zName = 0, *zDb = 0, *zP4;
    ProcRoutine sR;
    z = procToken(z+n, zEnd, &n, &t);
    if( procIs(z,n,"FUNCTION") ){
      m |= PDDL_FUNC;
    }else if( !procIs(z,n,"PROCEDURE") ){
      return 0;
    }
    memset(&s, 0, sizeof(s));
    memset(&sR, 0, sizeof(sR));
    s.pR = &sR;
    s.db = db;
    s.zStart = s.zLine = zSql;
    s.zEnd = zEnd;
    s.iLine = 1;
    procGoto(&s, z+n);
    if( procAccept(&s,"IF") ){
      procExpect(&s, "EXISTS");
      m |= PDDL_IFX;
    }
    zName = procName(&s);
    if( s.rc==0 && s.t==TK_DOT ){
      procNext(&s);
      zDb = zName;
      zName = procName(&s);
    }
    if( s.rc==0 && s.t!=0 && s.t!=TK_SEMI ) procSyntax(&s, "\";\"");
    *pzTail = s.t==TK_SEMI ? s.z+1 : zEnd;
    if( s.rc ){
      sqlite3ErrorMsg(pParse, "%s", s.zErr ? s.zErr : sqlite3ErrStr(s.rc));
      pParse->rc = s.rc;
    }else{
      zP4 = sqlite3MPrintf(db, "%c%s\001%s\001", m, zDb ? zDb : "", zName);
      if( zP4 ) procCode(pParse, PROC_DROP, 0, 0, zP4);
    }
    sqlite3_free(s.zErr);
    while( sR.pMem ){
      ProcMemBlk *pM = sR.pMem;
      sR.pMem = pM->pNext;
      sqlite3_free(pM);
    }
  }else if( procIs(z,n,"NEXT") ){
    z = procToken(z+n, zEnd, &n, &t);
    if( !procIs(z,n,"RESULT") ) return 0;
    z = procToken(z+n, zEnd, &n, &t);
    if( t!=0 && t!=TK_SEMI ) return 0;
    *pzTail = t==TK_SEMI ? z+1 : zEnd;
    procCode(pParse, PROC_NEXT, 0, 0, sqlite3DbStrDup(db, ""));
  }else{
    return 0;
  }
  if( pParse->nErr==0 && !db->mallocFailed ) sqlite3FinishCoding(pParse);
  return 1;
}

/***************************************************************************
** Implementation of OP_ProcExec
***************************************************************************/
/* Does the routine, or one that it calls, change a table that is not TEMP? */
static int procWrites(sqlite3 *db, ProcRoutine *pR, u32 iVisit, int nDepth){
  ProcName *pN;
  if( pR->eAccess ) return pR->eAccess==2;
  if( pR->bWrites ) return 1;
  if( pR->iVisit==iVisit || nDepth>SQLITE_MAX_PROC_DEPTH ) return 0;
  pR->iVisit = iVisit;
  for(pN=pR->pCallee; pN; pN=pN->pNext){
    ProcRoutine *pX = 0;
    char *zErr = 0;
    int bWr = 0;
    procLoad(db, pN->zDb, pN->zName, 0, &pX, &zErr);
    sqlite3_free(zErr);
    if( pX ){
      bWr = procWrites(db, pX, iVisit, nDepth+1);
      procUnref(pX);
    }
    if( bWr ) return 1;
  }
  return 0;
}
/* Begin a transaction on a database file.  Doing this up front means that
** the busy handler works, and that there is one snapshot for the CALL. */
static int procBeginTrans(sqlite3 *db, int iDb, int bWrite){
  Btree *pBt = db->aDb[iDb].pBt;
  int rc;
  if( pBt==0 ) return SQLITE_OK;
  if( bWrite
   && db->pProc->bAuto
   && db->nVdbeRead==1
   && sqlite3BtreeTxnState(pBt)==SQLITE_TXN_READ
  ){
    /* Reading sys_routines has started a read transaction.  End it, because
    ** the busy handler is not used to upgrade a read transaction. */
    rc = sqlite3BtreeCommit(pBt);
    if( rc ) return rc;
  }
  rc = sqlite3BtreeBeginTrans(pBt, bWrite, 0);
  return rc;
}
/* Run one of the internal statements that change sys_routines */
static int procDml(
  sqlite3 *db, const char *zDb, const char *zFmt,
  const char *z1, const char *z2, const char *z3, char **pzErr
){
  sqlite3_stmt *pStmt = 0;
  char *z = sqlite3_mprintf(zFmt, zDb);
  int rc;
  if( z==0 ) return SQLITE_NOMEM_BKPT;
  rc = sqlite3_prepare_v2(db, z, -1, &pStmt, 0);
  sqlite3_free(z);
  if( rc==SQLITE_OK ){
    if( z1 ) sqlite3_bind_text(pStmt, 1, z1, -1, SQLITE_STATIC);
    if( z2 ) sqlite3_bind_text(pStmt, 2, z2, -1, SQLITE_STATIC);
    if( z3 ) sqlite3_bind_text(pStmt, 3, z3, -1, SQLITE_STATIC);
    sqlite3_step(pStmt);
    rc = sqlite3_reset(pStmt);
  }
  if( rc ){
    *pzErr = sqlite3_mprintf("%s", sqlite3_errmsg(db));
    rc = sqlite3_extended_errcode(db);
  }
  sqlite3_finalize(pStmt);
  return rc;
}
static int procDdl(sqlite3 *db, int op, const char *zP4, char **pzErr){
  int m = zP4[0];
  const char *zKind = (m & PDDL_FUNC) ? "function" : "procedure";
  char *zCopy = sqlite3_mprintf("%s", &zP4[1]);
  char *zDb, *zName, *zSql;
  int iDb = -1;
  int bExists = 0;
  int rc = SQLITE_OK;
  if( zCopy==0 ) return SQLITE_NOMEM_BKPT;
  zDb = zCopy;
  zName = strchr(zDb, 1);
  *(zName++) = 0;
  zSql = strchr(zName, 1);
  *(zSql++) = 0;

  if( zDb[0] ){
    iDb = sqlite3FindDbName(db, zDb);
    if( iDb<0 ){
      *pzErr = sqlite3_mprintf("unknown database %s", zDb);
      rc = SQLITE_ERROR;
      goto ddl_done;
    }
    zDb = db->aDb[iDb].zDbSName;
    if( iDb!=1 ) rc = procBeginTrans(db, iDb, 1);
    if( rc==SQLITE_OK ){
      char *zSchemaErr = 0;
      sqlite3BtreeEnterAll(db);
      rc = sqlite3Init(db, &zSchemaErr);
      sqlite3BtreeLeaveAll(db);
      if( rc ) *pzErr = sqlite3_mprintf("%s", zSchemaErr);
      sqlite3DbFree(db, zSchemaErr);
    }
    if( rc ) goto ddl_done;
  }else{
    /* DROP without a schema: use the first database that has the name */
    ProcRoutine *pR = 0;
    rc = procLoad(db, 0, zName, m & PDDL_FUNC, &pR, pzErr);
    if( pR ) iDb = sqlite3FindDbName(db, pR->zDb);
    procUnref(pR);
    if( rc && pR==0 && (rc&0xff)!=SQLITE_ERROR ) goto ddl_done;
    if( rc ){             /* Text that does not parse can still be dropped */
      sqlite3_free(*pzErr);
      *pzErr = 0;
      iDb = 0;
    }
    if( iDb<0 ) iDb = 0;
    zDb = db->aDb[iDb].zDbSName;
    rc = iDb==1 ? SQLITE_OK : procBeginTrans(db, iDb, 1);
    if( rc ) goto ddl_done;
  }

  if( sqlite3FindTable(db, PROC_TABLE, zDb) ){
    sqlite3_stmt *pStmt = 0;
    char *z = sqlite3_mprintf(
        "SELECT 1 FROM \"%w\"." PROC_TABLE " WHERE kind=%Q AND name=%Q",
        zDb, zKind, zName);
    if( z==0 ){ rc = SQLITE_NOMEM_BKPT; goto ddl_done; }
    rc = sqlite3_prepare_v2(db, z, -1, &pStmt, 0);
    sqlite3_free(z);
    if( rc==SQLITE_OK ){
      bExists = sqlite3_step(pStmt)==SQLITE_ROW;
      rc = sqlite3_reset(pStmt);
    }
    if( rc ) *pzErr = sqlite3_mprintf("%s", sqlite3_errmsg(db));
    sqlite3_finalize(pStmt);
    if( rc ) goto ddl_done;
  }else if( op==PROC_CREATE ){
    rc = procDml(db, zDb,
       "CREATE TABLE \"%w\"." PROC_TABLE "("
         "kind TEXT NOT NULL CHECK(kind IN ('procedure','function')), "
         "name TEXT NOT NULL COLLATE NOCASE, "
         "sql TEXT NOT NULL, "
         "PRIMARY KEY(kind,name)) WITHOUT ROWID", 0, 0, 0, pzErr);
    if( rc ) goto ddl_done;
  }
  if( op==PROC_CREATE ){
    if( bExists && (m & PDDL_IFX) ) goto ddl_done;
    if( bExists && !(m & PDDL_REPLACE) ){
      *pzErr = sqlite3_mprintf("%s %s already exists", zKind, zName);
      rc = SQLITE_ERROR;
      goto ddl_done;
    }
    rc = procDml(db, zDb, "REPLACE INTO \"%w\"." PROC_TABLE
                 "(kind,name,sql) VALUES(?1,?2,?3)", zKind, zName, zSql, pzErr);
  }else if( !bExists ){
    if( m & PDDL_IFX ) goto ddl_done;
    *pzErr = sqlite3_mprintf("no such %s: %s", zKind, zName);
    rc = SQLITE_ERROR;
  }else{
    rc = procDml(db, zDb, "DELETE FROM \"%w\"." PROC_TABLE
                 " WHERE kind=?1 AND name=?2", zKind, zName, 0, pzErr);
  }
ddl_done:
  sqlite3_free(zCopy);
  return rc;
}
/* Publish the column names of a result set */
static int procSetColumns(Vdbe *p, ProcSpool *pSpool){
  int i, rc = SQLITE_OK;
  sqlite3VdbeSetNumCols(p, pSpool ? pSpool->nCol : 0);
  if( pSpool==0 ) return SQLITE_OK;
  if( p->aColName==0 ) return SQLITE_NOMEM_BKPT;
  for(i=0; i<pSpool->nCol && rc==SQLITE_OK; i++){
    rc = sqlite3VdbeSetColName(p, i, COLNAME_NAME, pSpool->azName[i],
                               SQLITE_TRANSIENT);
  }
  return rc;
}
static int procTopCall(
  sqlite3 *db, const char *zP4, int nArg, Mem *aArg,
  ProcSpool **ppOut, char **pzErr
){
  ProcRoutine *pR = 0;
  ProcRun s;
  ProcVar *pVar;
  ProcDb *pD;
  sqlite3_value **apArg = 0, **apOut;
  const char *zName = strchr(zP4, 1);
  char *zDb = 0;
  int i, rc;
  int nOut = 0;

  if( zName ){
    zDb = sqlite3_mprintf("%.*s", (int)(zName-zP4), zP4);
    if( zDb==0 ) return SQLITE_NOMEM_BKPT;
    zName++;
  }else{
    zName = zP4;
  }
  rc = procLoad(db, zDb, zName, 0, &pR, pzErr);
  sqlite3_free(zDb);
  if( rc ) return rc;
  if( pR==0 ){
    *pzErr = sqlite3_mprintf("no such procedure: %s", zName);
    return SQLITE_ERROR;
  }
  memset(&s, 0, sizeof(s));
  s.db = db;
  pD = procDb(db);
  if( pD==0 ){ rc = SQLITE_NOMEM_BKPT; goto top_done; }
  s.nDepth = pD->nFuncDepth;
  rc = procBeginTrans(db, 0, procWrites(db, pR, ++pD->iVisit, 0));
  if( rc ) goto top_done;

  apArg = sqlite3_malloc64(sizeof(sqlite3_value*)*2*(i64)(MAX(nArg,pR->nParam)+1));
  if( apArg==0 ){ rc = SQLITE_NOMEM_BKPT; goto top_done; }
  memset(apArg, 0, sizeof(sqlite3_value*)*2*(i64)(MAX(nArg,pR->nParam)+1));
  apOut = &apArg[MAX(nArg,pR->nParam)+1];
  for(i=0; i<nArg; i++) apArg[i] = &aArg[i];
  for(i=0, pVar=pR->pParam->pVar; pVar; pVar=pVar->pNext, i++){
    if( pVar->eMode==PMODE_IN ) continue;
    nOut++;
    apOut[i] = sqlite3ValueNew(db);
    if( apOut[i]==0 ){ rc = SQLITE_NOMEM_BKPT; goto top_free; }
  }
  s.nMinSp = db->nSavepoint+1;
  if( procCallRoutine(&s, pR, nArg, apArg, apOut, 0)!=FLOW_OK ){
    rc = s.err.rc;
    *pzErr = procFinalMsg(&s);
  }else if( nOut ){
    /* The OUT parameters are the last result set */
    ProcSpool *pNew = procSpoolNew(db, nOut);
    sqlite3_value **apRow = sqlite3_malloc64(sizeof(sqlite3_value*)*(i64)nOut);
    int j = 0;
    if( pNew==0 || apRow==0 ){
      rc = SQLITE_NOMEM_BKPT;
    }else{
      for(i=0, pVar=pR->pParam->pVar; pVar; pVar=pVar->pNext, i++){
        if( apOut[i]==0 ) continue;
        pNew->azName[j] = sqlite3_mprintf("%s", pVar->zName);
        if( pNew->azName[j]==0 ) rc = SQLITE_NOMEM_BKPT;
        apRow[j++] = apOut[i];
      }
      if( rc==SQLITE_OK ) rc = procSpoolAdd(pNew, apRow);
    }
    sqlite3_free(apRow);
    if( rc ){
      procSpoolFree(pNew);
    }else{
      procAddResult(&s, pNew);
    }
  }
top_free:
  for(i=0; i<pR->nParam; i++) sqlite3ValueFree(apOut[i]);
  sqlite3_free(apArg);
top_done:
  if( rc ){
    procSpoolFreeList(s.pFirst);
    s.pFirst = 0;
  }
  *ppOut = s.pFirst;
  procCondClear(&s.err);
  procUnref(pR);
  return rc;
}
/* Destructor for the register that holds the current result set */
static void procSpoolDel(void *p){
  procSpoolFree((ProcSpool*)p);
}
int sqlite3ProcExec(
  Vdbe *p, int op, Mem *aArg, int nArg, const char *zP4, Mem *pOut, char **pzErr
){
  sqlite3 *db = p->db;
  ProcSpool *pRes = 0;
  ProcDb *pD;
  int rc = SQLITE_OK;
  *pzErr = 0;
  pD = procDb(db);
  if( pD==0 ) return SQLITE_NOMEM_BKPT;
  if( op==PROC_NEXT ){
    pRes = pD->pPending;
    if( pRes ){
      pD->pPending = pRes->pNext;
      pRes->pNext = 0;
    }
  }else{
    int bAuto = db->autoCommit;
    int nSp = db->nSavepoint;
    pD->bAuto = (u8)bAuto;
    if( op==PROC_CALL ){
      procSpoolFreeList(pD->pPending);
      pD->pPending = 0;
    }
    if( db->nStatement>0 || sqlite3VtabInSync(db) ){
      *pzErr = sqlite3_mprintf("cannot run a procedure - "
                               "SQL statements in progress");
      return SQLITE_BUSY;
    }
    /* With autocommit turned off, no nested statement can commit.  The
    ** commit happens when the CALL statement itself is finished. */
    db->autoCommit = 0;
    db->nVDestroy++;      /* So that DROP TABLE ignores this statement */
    if( op==PROC_CALL ){
      rc = procTopCall(db, zP4, nArg, aArg, &pRes, pzErr);
    }else{
      rc = procSpBegin(db);
      if( rc==SQLITE_OK ){
        int iSp = db->nSavepoint-1;
        rc = procDdl(db, op, zP4, pzErr);
        if( db->nSavepoint>iSp ){
          int rc2 = SQLITE_OK;
          if( rc ) rc2 = procSpEnd(db, iSp, SAVEPOINT_ROLLBACK);
          if( rc2==SQLITE_OK ) rc2 = procSpEnd(db, iSp, SAVEPOINT_RELEASE);
          if( rc==SQLITE_OK ) rc = rc2;
        }
      }
    }
    db->nVDestroy--;
    if( db->nSavepoint>nSp ){
      /* A savepoint could not be rolled back or released */
      assert( rc!=SQLITE_OK );
      sqlite3RollbackAll(db, SQLITE_ABORT_ROLLBACK);
      sqlite3CloseSavepoints(db);
      db->autoCommit = 1;
    }
    if( rc==SQLITE_IOERR_NOMEM ) rc = SQLITE_NOMEM_BKPT;
    if( bAuto ){
      assert( db->nSavepoint==0 );
      db->autoCommit = 1;
    }
  }
  if( rc==SQLITE_OK && pRes ){
    pD = procDb(db);
    if( pD && pRes->pNext ){
      pD->pPending = pRes->pNext;
      pRes->pNext = 0;
    }
  }
  if( rc==SQLITE_OK && op!=PROC_CREATE && op!=PROC_DROP ){
    rc = procSetColumns(p, pRes);
  }
  sqlite3VdbeMemRelease(pOut);
  if( rc==SQLITE_OK && pRes ){
    pOut->flags = MEM_Blob|MEM_Dyn;
    pOut->z = (char*)pRes;
    pOut->n = 0;
    pOut->xDel = procSpoolDel;
  }else{
    procSpoolFree(pRes);
    pOut->flags = MEM_Null;
  }
  return rc;
}
/* Implementation of OP_ProcRow.  Set *paRow to the next row. */
int sqlite3ProcRow(Mem *pIn, Mem **paRow){
  ProcSpool *pSpool;
  int rc;
  if( (pIn->flags & MEM_Dyn)==0 ) return SQLITE_DONE;
  assert( pIn->xDel==procSpoolDel );
  pSpool = (ProcSpool*)pIn->z;
  rc = procSpoolNext(pSpool);
  if( rc==SQLITE_ROW ) *paRow = pSpool->aMem;
  return rc;
}
/* A syntax error was found while compiling with this ProcBind */
void sqlite3ProcSyntaxError(Parse *pParse){
  if( pParse->pProcBind ) pParse->pProcBind->bSyntax = 1;
}
/* The parse is starting (again): forget the references from last time */
void sqlite3ProcBindReset(ProcBind *p){
  p->nRef = 0;
}
