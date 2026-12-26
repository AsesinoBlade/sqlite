/* Automatically generated.  Do not edit */
/* See the tool/mkopcodeh.tcl script for details */
#define OP_ProcExec        0
#define OP_Savepoint       1
#define OP_AutoCommit      2
#define OP_Transaction     3
#define OP_Checkpoint      4
#define OP_JournalMode     5
#define OP_Vacuum          6
#define OP_VFilter         7 /* jump, synopsis: iplan=r[P3] zplan='P4'     */
#define OP_VUpdate         8 /* synopsis: data=r[P3@P2]                    */
#define OP_Init            9 /* jump0, synopsis: Start at P2               */
#define OP_Goto           10 /* jump                                       */
#define OP_Gosub          11 /* jump                                       */
#define OP_InitCoroutine  12 /* jump0                                      */
#define OP_Yield          13 /* jump0                                      */
#define OP_ProcRow        14 /* jump                                       */
#define OP_MustBeInt      15 /* jump0                                      */
#define OP_Jump           16 /* jump                                       */
#define OP_Once           17 /* jump                                       */
#define OP_If             18 /* jump                                       */
#define OP_Not            19 /* same as TK_NOT, synopsis: r[P2]= !r[P1]    */
#define OP_IfNot          20 /* jump                                       */
#define OP_IsType         21 /* jump, synopsis: if typeof(P1.P3) in P5 goto P2 */
#define OP_IfNullRow      22 /* jump, synopsis: if P1.nullRow then r[P3]=NULL, goto P2 */
#define OP_SeekLT         23 /* jump0, synopsis: key=r[P3@P4]              */
#define OP_SeekLE         24 /* jump0, synopsis: key=r[P3@P4]              */
#define OP_SeekGE         25 /* jump0, synopsis: key=r[P3@P4]              */
#define OP_SeekGT         26 /* jump0, synopsis: key=r[P3@P4]              */
#define OP_IfNoHope       27 /* jump, synopsis: key=r[P3@P4]               */
#define OP_NoConflict     28 /* jump, synopsis: key=r[P3@P4]               */
#define OP_NotFound       29 /* jump, synopsis: key=r[P3@P4]               */
#define OP_Found          30 /* jump, synopsis: key=r[P3@P4]               */
#define OP_SeekRowid      31 /* jump0, synopsis: intkey=r[P3]              */
#define OP_NotExists      32 /* jump, synopsis: intkey=r[P3]               */
#define OP_Last           33 /* jump0                                      */
#define OP_IfSizeBetween  34 /* jump                                       */
#define OP_SorterSort     35 /* jump                                       */
#define OP_Sort           36 /* jump                                       */
#define OP_Rewind         37 /* jump0                                      */
#define OP_IfEmpty        38 /* jump, synopsis: if( empty(P1) ) goto P2    */
#define OP_SorterNext     39 /* jump                                       */
#define OP_Prev           40 /* jump                                       */
#define OP_Next           41 /* jump                                       */
#define OP_IdxLE          42 /* jump, synopsis: key=r[P3@P4]               */
#define OP_Or             43 /* same as TK_OR, synopsis: r[P3]=(r[P1] || r[P2]) */
#define OP_And            44 /* same as TK_AND, synopsis: r[P3]=(r[P1] && r[P2]) */
#define OP_IdxGT          45 /* jump, synopsis: key=r[P3@P4]               */
#define OP_IdxLT          46 /* jump, synopsis: key=r[P3@P4]               */
#define OP_IdxGE          47 /* jump, synopsis: key=r[P3@P4]               */
#define OP_IFindKey       48 /* jump                                       */
#define OP_RowSetRead     49 /* jump, synopsis: r[P3]=rowset(P1)           */
#define OP_RowSetTest     50 /* jump, synopsis: if r[P3] in rowset(P1) goto P2 */
#define OP_IsNull         51 /* jump, same as TK_ISNULL, synopsis: if r[P1]==NULL goto P2 */
#define OP_NotNull        52 /* jump, same as TK_NOTNULL, synopsis: if r[P1]!=NULL goto P2 */
#define OP_Ne             53 /* jump, same as TK_NE, synopsis: IF r[P3]!=r[P1] */
#define OP_Eq             54 /* jump, same as TK_EQ, synopsis: IF r[P3]==r[P1] */
#define OP_Gt             55 /* jump, same as TK_GT, synopsis: IF r[P3]>r[P1] */
#define OP_Le             56 /* jump, same as TK_LE, synopsis: IF r[P3]<=r[P1] */
#define OP_Lt             57 /* jump, same as TK_LT, synopsis: IF r[P3]<r[P1] */
#define OP_Ge             58 /* jump, same as TK_GE, synopsis: IF r[P3]>=r[P1] */
#define OP_ElseEq         59 /* jump, same as TK_ESCAPE                    */
#define OP_Program        60 /* jump0                                      */
#define OP_FkIfZero       61 /* jump, synopsis: if fkctr[P1]==0 goto P2    */
#define OP_IfPos          62 /* jump, synopsis: if r[P1]>0 then r[P1]-=P3, goto P2 */
#define OP_IfNotZero      63 /* jump, synopsis: if r[P1]!=0 then r[P1]--, goto P2 */
#define OP_DecrJumpZero   64 /* jump, synopsis: if (--r[P1])==0 goto P2    */
#define OP_IncrVacuum     65 /* jump                                       */
#define OP_VNext          66 /* jump                                       */
#define OP_Filter         67 /* jump, synopsis: if key(P3@P4) not in filter(P1) goto P2 */
#define OP_PureFunc       68 /* synopsis: r[P3]=func(r[P2@NP])             */
#define OP_Function       69 /* synopsis: r[P3]=func(r[P2@NP])             */
#define OP_Return         70
#define OP_EndCoroutine   71
#define OP_HaltIfNull     72 /* synopsis: if r[P3]=null halt               */
#define OP_Halt           73
#define OP_Integer        74 /* synopsis: r[P2]=P1                         */
#define OP_Int64          75 /* synopsis: r[P2]=PINT13                     */
#define OP_String         76 /* synopsis: r[P2]='P4' (len=P1)              */
#define OP_BeginSubrtn    77 /* synopsis: r[P2]=NULL                       */
#define OP_Null           78 /* synopsis: r[P2..P3]=NULL                   */
#define OP_SoftNull       79 /* synopsis: r[P1]=NULL                       */
#define OP_Blob           80 /* synopsis: r[P2]=P4 (len=P1)                */
#define OP_Variable       81 /* synopsis: r[P2]=parameter(P1)              */
#define OP_Move           82 /* synopsis: r[P2@P3]=r[P1@P3]                */
#define OP_Copy           83 /* synopsis: r[P2@P3+1]=r[P1@P3+1]            */
#define OP_SCopy          84 /* synopsis: r[P2]=r[P1]                      */
#define OP_IntCopy        85 /* synopsis: r[P2]=r[P1]                      */
#define OP_FkCheck        86
#define OP_ResultRow      87 /* synopsis: output=r[P1@P2]                  */
#define OP_CollSeq        88
#define OP_AddImm         89 /* synopsis: r[P1]=r[P1]+P2                   */
#define OP_RealAffinity   90
#define OP_Cast           91 /* synopsis: affinity(r[P1])                  */
#define OP_Permutation    92
#define OP_Compare        93 /* synopsis: r[P1@P3] <-> r[P2@P3]            */
#define OP_IsTrue         94 /* synopsis: r[P2] = coalesce(r[P1]==TRUE,P3) ^ P4 */
#define OP_ZeroOrNull     95 /* synopsis: r[P2] = 0 OR NULL                */
#define OP_Offset         96 /* synopsis: r[P3] = sqlite_offset(P1)        */
#define OP_Column         97 /* synopsis: r[P3]=PX cursor P1 column P2     */
#define OP_TypeCheck      98 /* synopsis: typecheck(r[P1@P2])              */
#define OP_Affinity       99 /* synopsis: affinity(r[P1@P2])               */
#define OP_MakeRecord    100 /* synopsis: r[P3]=mkrec(r[P1@P2])            */
#define OP_Count         101 /* synopsis: r[P2]=count()                    */
#define OP_ReadCookie    102
#define OP_SetCookie     103
#define OP_BitAnd        104 /* same as TK_BITAND, synopsis: r[P3]=r[P1]&r[P2] */
#define OP_BitOr         105 /* same as TK_BITOR, synopsis: r[P3]=r[P1]|r[P2] */
#define OP_ShiftLeft     106 /* same as TK_LSHIFT, synopsis: r[P3]=r[P2]<<r[P1] */
#define OP_ShiftRight    107 /* same as TK_RSHIFT, synopsis: r[P3]=r[P2]>>r[P1] */
#define OP_Add           108 /* same as TK_PLUS, synopsis: r[P3]=r[P1]+r[P2] */
#define OP_Subtract      109 /* same as TK_MINUS, synopsis: r[P3]=r[P2]-r[P1] */
#define OP_Multiply      110 /* same as TK_STAR, synopsis: r[P3]=r[P1]*r[P2] */
#define OP_Divide        111 /* same as TK_SLASH, synopsis: r[P3]=r[P2]/r[P1] */
#define OP_Remainder     112 /* same as TK_REM, synopsis: r[P3]=r[P2]%r[P1] */
#define OP_Concat        113 /* same as TK_CONCAT, synopsis: r[P3]=r[P2]+r[P1] */
#define OP_ReopenIdx     114 /* synopsis: root=P2 iDb=P3                   */
#define OP_OpenRead      115 /* synopsis: root=P2 iDb=P3                   */
#define OP_BitNot        116 /* same as TK_BITNOT, synopsis: r[P2]= ~r[P1] */
#define OP_OpenWrite     117 /* synopsis: root=P2 iDb=P3                   */
#define OP_OpenDup       118
#define OP_String8       119 /* same as TK_STRING, synopsis: r[P2]='P4'    */
#define OP_OpenAutoindex 120 /* synopsis: nColumn=P2                       */
#define OP_OpenEphemeral 121 /* synopsis: nColumn=P2                       */
#define OP_SorterOpen    122
#define OP_SequenceTest  123 /* synopsis: if( cursor[P1].ctr++ ) pc = P2   */
#define OP_OpenPseudo    124 /* synopsis: P3 columns in r[P2]              */
#define OP_Close         125
#define OP_ColumnsUsed   126 /* synopsis: Cursor P1 uses columns PHEX23    */
#define OP_SeekScan      127 /* synopsis: Scan-ahead up to P1 rows         */
#define OP_SeekHit       128 /* synopsis: set P2<=seekHit<=P3              */
#define OP_Sequence      129 /* synopsis: r[P2]=cursor[P1].ctr++           */
#define OP_NewRowid      130 /* synopsis: r[P2]=rowid                      */
#define OP_Insert        131 /* synopsis: intkey=r[P3] data=r[P2]          */
#define OP_RowCell       132
#define OP_Delete        133
#define OP_ResetCount    134
#define OP_SorterCompare 135 /* synopsis: if key(P1)!=trim(r[P3],P4) goto P2 */
#define OP_SorterData    136 /* synopsis: r[P2]=data                       */
#define OP_RowData       137 /* synopsis: r[P2]=data                       */
#define OP_Rowid         138 /* synopsis: r[P2]=PX rowid of P1             */
#define OP_Stale         139
#define OP_NullRow       140
#define OP_SeekEnd       141
#define OP_IdxInsert     142 /* synopsis: key=r[P2]                        */
#define OP_SorterInsert  143 /* synopsis: key=r[P2]                        */
#define OP_IdxDelete     144 /* synopsis: key=r[P2@P5]                     */
#define OP_DeferredSeek  145 /* synopsis: Move P3 to P1.rowid if needed    */
#define OP_IdxRowid      146 /* synopsis: r[P2]=rowid                      */
#define OP_FinishSeek    147
#define OP_Destroy       148
#define OP_DbLock        149
#define OP_NoWriter      150
#define OP_Clear         151
#define OP_ResetSorter   152
#define OP_CreateBtree   153 /* synopsis: r[P2]=root iDb=P1 flags=P3       */
#define OP_SqlExec       154
#define OP_Real          155 /* same as TK_FLOAT, synopsis: r[P2]=PDBL13   */
#define OP_ParseSchema   156
#define OP_LoadAnalysis  157
#define OP_DropTable     158
#define OP_DropIndex     159
#define OP_DropTrigger   160
#define OP_IntegrityCk   161
#define OP_RowSetAdd     162 /* synopsis: rowset(P1)=r[P2]                 */
#define OP_Param         163
#define OP_FkCounter     164 /* synopsis: fkctr[P1]+=P2                    */
#define OP_MemMax        165 /* synopsis: r[P1]=max(r[P1],r[P2])           */
#define OP_OffsetLimit   166 /* synopsis: if r[P1]>0 then r[P2]=r[P1]+max(0,r[P3]) else r[P2]=(-1) */
#define OP_AggInverse    167 /* synopsis: accum=r[P3] inverse(r[P2@P5])    */
#define OP_AggStep       168 /* synopsis: accum=r[P3] step(r[P2@P5])       */
#define OP_AggStep1      169 /* synopsis: accum=r[P3] step(r[P2@P5])       */
#define OP_AggValue      170 /* synopsis: r[P3]=value N=P2                 */
#define OP_AggFinal      171 /* synopsis: accum=r[P1] N=P2                 */
#define OP_Expire        172
#define OP_CursorLock    173
#define OP_CursorUnlock  174
#define OP_TableLock     175 /* synopsis: iDb=P1 root=P2 write=P3          */
#define OP_VBegin        176
#define OP_VCreate       177
#define OP_VDestroy      178
#define OP_VOpen         179
#define OP_VCheck        180
#define OP_VInitIn       181 /* synopsis: r[P2]=ValueList(P1,P3)           */
#define OP_VColumn       182 /* synopsis: r[P3]=vcolumn(P2)                */
#define OP_VRename       183
#define OP_Pagecount     184
#define OP_MaxPgcnt      185
#define OP_ClrSubtype    186 /* synopsis: r[P1].subtype = 0                */
#define OP_GetSubtype    187 /* synopsis: r[P2] = r[P1].subtype            */
#define OP_SetSubtype    188 /* synopsis: r[P2].subtype = r[P1]            */
#define OP_FilterAdd     189 /* synopsis: filter(P1) += key(P3@P4)         */
#define OP_Trace         190
#define OP_CursorHint    191
#define OP_ReleaseReg    192 /* synopsis: release r[P1@P2] mask P3         */
#define OP_Noop          193
#define OP_Explain       194
#define OP_Abortable     195

/* Properties such as "out2" or "jump" that are specified in
** comments following the "case" for each opcode in the vdbe.c
** are encoded into bitvectors as follows:
*/
#define OPFLG_JUMP        0x01  /* jump:  P2 holds jmp target */
#define OPFLG_IN1         0x02  /* in1:   P1 is an input */
#define OPFLG_IN2         0x04  /* in2:   P2 is an input */
#define OPFLG_IN3         0x08  /* in3:   P3 is an input */
#define OPFLG_OUT2        0x10  /* out2:  P2 is an output */
#define OPFLG_OUT3        0x20  /* out3:  P3 is an output */
#define OPFLG_NCYCLE      0x40  /* ncycle:Cycles count against P1 */
#define OPFLG_JUMP0       0x80  /* jump0:  P2 might be zero */
#define OPFLG_INITIALIZER {\
/*   0 */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x41,\
/*   8 */ 0x00, 0x81, 0x01, 0x01, 0x81, 0x83, 0x01, 0x83,\
/*  16 */ 0x01, 0x01, 0x03, 0x12, 0x03, 0x01, 0x01, 0xc9,\
/*  24 */ 0xc9, 0xc9, 0xc9, 0x49, 0x49, 0x49, 0x49, 0xc9,\
/*  32 */ 0x49, 0xc1, 0x01, 0x41, 0x41, 0xc1, 0x01, 0x01,\
/*  40 */ 0x41, 0x41, 0x41, 0x26, 0x26, 0x41, 0x41, 0x41,\
/*  48 */ 0x09, 0x23, 0x0b, 0x03, 0x03, 0x0b, 0x0b, 0x0b,\
/*  56 */ 0x0b, 0x0b, 0x0b, 0x01, 0x81, 0x01, 0x03, 0x03,\
/*  64 */ 0x03, 0x01, 0x41, 0x01, 0x00, 0x00, 0x02, 0x02,\
/*  72 */ 0x08, 0x00, 0x10, 0x10, 0x10, 0x00, 0x10, 0x00,\
/*  80 */ 0x10, 0x10, 0x00, 0x00, 0x10, 0x10, 0x00, 0x00,\
/*  88 */ 0x00, 0x02, 0x02, 0x02, 0x00, 0x00, 0x12, 0x1e,\
/*  96 */ 0x20, 0x40, 0x00, 0x00, 0x00, 0x10, 0x10, 0x00,\
/* 104 */ 0x26, 0x26, 0x26, 0x26, 0x26, 0x26, 0x26, 0x26,\
/* 112 */ 0x26, 0x26, 0x40, 0x40, 0x12, 0x00, 0x40, 0x10,\
/* 120 */ 0x40, 0x40, 0x00, 0x00, 0x00, 0x40, 0x00, 0x40,\
/* 128 */ 0x40, 0x10, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00,\
/* 136 */ 0x40, 0x00, 0x50, 0x00, 0x00, 0x40, 0x04, 0x04,\
/* 144 */ 0x00, 0x40, 0x50, 0x40, 0x10, 0x00, 0x00, 0x00,\
/* 152 */ 0x00, 0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,\
/* 160 */ 0x00, 0x00, 0x06, 0x10, 0x00, 0x04, 0x1a, 0x00,\
/* 168 */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,\
/* 176 */ 0x00, 0x00, 0x00, 0x40, 0x10, 0x50, 0x40, 0x00,\
/* 184 */ 0x10, 0x10, 0x02, 0x12, 0x12, 0x00, 0x00, 0x00,\
/* 192 */ 0x00, 0x00, 0x00, 0x00,}

/* The resolve3P2Values() routine is able to run faster if it knows
** the value of the largest JUMP opcode.  The smaller the maximum
** JUMP opcode the better, so the mkopcodeh.tcl script that
** generated this include file strives to group all JUMP opcodes
** together near the beginning of the list.
*/
#define SQLITE_MX_JUMP_OPCODE  67  /* Maximum JUMP opcode */
