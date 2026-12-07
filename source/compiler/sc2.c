/*  Pawn compiler - File input, preprocessing and lexical analysis functions
 *
 *  Copyright (c) ITB CompuPhase, 1997-2006
 *
 *  This software is provided "as-is", without any express or implied warranty.
 *  In no event will the authors be held liable for any damages arising from
 *  the use of this software.
 *
 *  Permission is granted to anyone to use this software for any purpose,
 *  including commercial applications, and to alter it and redistribute it
 *  freely, subject to the following restrictions:
 *
 *  1.  The origin of this software must not be misrepresented; you must not
 *      claim that you wrote the original software. If you use this software in
 *      a product, an acknowledgment in the product documentation would be
 *      appreciated but is not required.
 *  2.  Altered source versions must be plainly marked as such, and must not be
 *      misrepresented as being the original software.
 *  3.  This notice may not be removed or altered from any source distribution.
 *
 *  Version: $Id: sc2.c 3655 2006-10-23 20:17:52Z thiadmer $
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>
#if defined _WIN32
  #include <io.h>
  #include <windows.h>
#elif defined __unix__ || defined __APPLE__
  #include <unistd.h>
#endif
#include "lstring.h"
#include "sc.h"
#if defined LINUX || defined __FreeBSD__ || defined __OpenBSD__
  #include <sclinux.h>
#endif

#if defined FORTIFY
  #include <alloc/fortify.h>
#endif

#if defined __WIN32__ || defined _WIN32 || defined _Windows
  #if !defined S_ISDIR
    #define S_ISDIR(m) (((m) & _S_IFDIR) == _S_IFDIR)
  #endif
#endif

/* flags for litchar() */
#define RAWMODE         1
#define UTF8MODE        2
#define STRINGIZE       4
static cell litchar(const unsigned char **lptr,int flags);
static symbol *find_symbol(const symbol *root,const char *name,int fnumber,int automaton,int *cmptag);

static void substallpatterns(unsigned char *line,int buffersize);
static int match(char *st,int end);
static int alpha(char c);

#define SKIPMODE      1 /* bit field in "#if" stack */
#define PARSEMODE     2 /* bit field in "#if" stack */
#define HANDLED_ELSE  4 /* bit field in "#if" stack */
#define SKIPPING      (skiplevel>0 && (ifstack[skiplevel-1] & SKIPMODE)==SKIPMODE)

static short icomment;  /* currently in multiline comment? */
static char ifstack[sCOMP_STACK]; /* "#if" stack */
static short iflevel;   /* nesting level if #if/#else/#endif */
static short skiplevel; /* level at which we started skipping (including nested #if .. #endif) */
static unsigned char term_expr[] = "";
static int listline=-1; /* "current line" for the list file */


/* Each include owns the input state it suspended. The source-file stack
 * is also unwound if a fatal error aborts compilation inside an include. */
typedef struct include_frame {
  struct include_frame *previous;
  FILE *file;
  char *name;
  constvalue *library;
  int line;
  short file_number,utf8,comment,if_base;
} include_frame;

static include_frame *include_stack;
static short include_if_base;

SC_FUNC void clear_include_stack(void)
{
  while (include_stack!=NULL) {
    include_frame *frame=include_stack;
    include_stack=frame->previous;
    if (frame->file!=inpf_org)
      pc_closesrc(frame->file);
    free(frame->name);
    free(frame);
  }
}

/* In compatibility mode, the opened file is the guard key. The public
 * _inc_ constant still lets legacy libraries explicitly reinclude a file. */
typedef struct include_guard {
  struct include_guard *next;
  char marker[sNAMEMAX+1];
  char key[1];
} include_guard;

static hashtable_t included_files;
static int included_files_initialized;
static uint32_t murmurhash2_aligned(const void *key,int len,uint32_t seed);

SC_FUNC void clear_include_guards(void)
{
  if (included_files_initialized) {
    include_guard **items=(include_guard**)hashtable_items(&included_files);
    int i,count=hashtable_count(&included_files);
    for (i=0; i<count; i++) {
      include_guard *entry=items[i];
      while (entry!=NULL) {
        include_guard *next=entry->next;
        free(entry);
        entry=next;
      }
    }
    hashtable_term(&included_files);
    included_files_initialized=FALSE;
  }
}

static int remember_include(const char *identity,const char *marker)
{
  include_guard **bucket,*entry;
  size_t length=strlen(identity);
  HASHTABLE_U64 key=(HASHTABLE_U64)murmurhash2_aligned(identity,(int)length,0);
  int first_read=TRUE;

  if (!included_files_initialized) {
    hashtable_init(&included_files,sizeof(include_guard*),64,NULL);
    included_files_initialized=TRUE;
  }
  bucket=(include_guard**)hashtable_find(&included_files,key);
  for (entry=bucket!=NULL ? *bucket : NULL; entry!=NULL; entry=entry->next) {
    if (strcmp(entry->key,identity)==0) {
      first_read=entry->marker[0]!='\0'
                 && find_symbol(&glbtab,entry->marker,fcurrent,-1,NULL)==NULL;
      break;
    }
  }
  if (entry==NULL) {
    entry=(include_guard*)malloc(sizeof(*entry)+length);
    if (entry==NULL)
      return -1;
    memcpy(entry->key,identity,length+1);
    entry->marker[0]='\0';
    entry->next=bucket!=NULL ? *bucket : NULL;
    if (bucket!=NULL) {
      *bucket=entry;
    } else if (!hashtable_insert(&included_files,key,&entry)) {
      free(entry);
      return -1;
    }
  }
  if (first_read)
    entry->marker[0]='\0';
  if (marker!=NULL && entry->marker[0]=='\0')
    strcpy(entry->marker,marker);
  return first_read;
}

static int remember_resolved_include(FILE *file,const char *path,const char *marker)
{
  #if defined _WIN32
    BY_HANDLE_FILE_INFORMATION info;
    char identity[32];
    if (GetFileInformationByHandle((HANDLE)_get_osfhandle(_fileno(file)),&info)
        && (info.nFileIndexHigh!=0 || info.nFileIndexLow!=0)) {
      sprintf(identity,"|%08lx%08lx%08lx",(unsigned long)info.dwVolumeSerialNumber,
              (unsigned long)info.nFileIndexHigh,(unsigned long)info.nFileIndexLow);
      return remember_include(identity,marker);
    }
    {
      char absolute[_MAX_PATH+6];
      if (_fullpath(absolute,path,sizeof absolute)!=NULL)
        return remember_include(absolute,marker);
    }
  #elif defined __unix__ || defined __APPLE__
    struct stat st;
    if (fstat(fileno(file),&st)==0 && st.st_ino!=0) {
      char identity[2*sizeof(uintmax_t)*CHAR_BIT+4];
      sprintf(identity,"|%" PRIuMAX ":%" PRIuMAX,(uintmax_t)st.st_dev,(uintmax_t)st.st_ino);
      return remember_include(identity,marker);
    }
    {
      char *absolute=realpath(path,NULL);
      if (absolute!=NULL) {
        int result=remember_include(absolute,marker);
        free(absolute);
        return result;
      }
    }
  #endif
  return remember_include(path,marker);
}

/* Reuse resolutions within one compilation, including its later passes.
 * The key includes every per-request input to search order. Changes to -D
 * or the -i list invalidate the cache. File contents are always reopened. */
#define INCLUDE_CACHE_SLOTS 4096
typedef struct {
  unsigned short name_length,parent_length;
  unsigned char mode,found;
  char text[1];  /* name, parent dir bytes, and optionally the resolved path */
} include_result;

static include_result *include_cache[INCLUDE_CACHE_SLOTS];
static int include_cache_used;

SC_FUNC void clear_include_cache(void)
{
  if (include_cache_used) {
    size_t i;
    for (i=0; i<INCLUDE_CACHE_SLOTS; i++)
      free(include_cache[i]);
    memset(include_cache,0,sizeof include_cache);
    include_cache_used=FALSE;
  }
}

static int enter_include(const char *name,const char *marker,int exact,char *selected,int *cacheable)
{
  static const char extensions[][6]={ "", ".inc", ".p", ".pawn" };
  char candidate[_MAX_PATH+sizeof extensions[0]];
  include_frame *frame;

  size_t length=strlen(name);
  unsigned int ext;
  FILE *fp=NULL;
  char *path;

  if (length==0 || length>=sizeof candidate)
    return FALSE;
  memcpy(candidate,name,length+1);
  #if DIRSEP_CHAR!='\\'
    if (pc_compat) {
      size_t i;
      for (i=0; i<length; i++)
        if (candidate[i]=='\\')
          candidate[i]=DIRSEP_CHAR;
    }
  #endif

  for (ext=0; ext<(exact ? 1 : sizeof extensions/sizeof extensions[0]); ext++) {
    PC_PROFILE_BEGIN(inc_probe);
    if (strlen(extensions[ext])>=sizeof candidate-length) {
      PC_PROFILE_END(inc_probe,0);
      continue;
    }
    strcpy(candidate+length,extensions[ext]);

    #if !defined _WIN32
      {
        struct stat st;
        if (stat(candidate,&st)!=0) {
          if (cacheable!=NULL && errno!=ENOENT && errno!=ENOTDIR)
            *cacheable=FALSE;
          PC_PROFILE_END(inc_probe,0);
          continue;
        }
        if (S_ISDIR(st.st_mode)) {
          PC_PROFILE_END(inc_probe,0);
          continue;
        }
      }
    #endif
    /* Windows fopen rejects directories, so the open also tests existence. */
    fp=(FILE*)pc_opensrc(candidate);
    if (fp==NULL && cacheable!=NULL && errno!=ENOENT && errno!=ENOTDIR)
      *cacheable=FALSE;
    PC_PROFILE_END(inc_probe,fp!=NULL);
    if (fp!=NULL)
      break;
  }
  if (fp==NULL)
    return FALSE;

  if (selected!=NULL)
    strcpy(selected,candidate);
  if (pc_compat) {
    int status=remember_resolved_include(fp,candidate,marker);
    if (status>=0 && marker!=NULL && find_symbol(&glbtab,marker,fcurrent,-1,NULL)==NULL)
      add_constant((char*)marker,1,sGLOBAL,0);
    if (status<=0) {
      pc_closesrc(fp);
      if (status<0)
        error(103);
      return TRUE;
    }
  }
  length=strlen(candidate)+1;
  path=(char*)malloc(length);
  frame=(include_frame*)malloc(sizeof(*frame));
  if (path==NULL || frame==NULL) {
    free(path);
    free(frame);
    pc_closesrc(fp);
    error(103);
    return FALSE;
  }
  memcpy(path,candidate,length);

  assert(!SKIPPING && skiplevel==iflevel);
  frame->previous=include_stack;
  frame->file=inpf;
  frame->name=inpfname;
  frame->library=curlibrary;
  frame->line=fline;
  frame->file_number=fcurrent;
  frame->utf8=sc_is_utf8;
  frame->comment=icomment;
  frame->if_base=include_if_base;
  include_stack=frame;
  include_if_base=iflevel;
  inpfname=path;

  inpf=fp;                  /* set input file pointer to include file */
  fnumber++;
  fline=0;                  /* set current line number to 0 */
  fcurrent=fnumber;
  icomment=0;               /* not in a comment */
  insert_dbgfile(inpfname);
  setfiledirect(inpfname);
  setfileconst(inpfname);
  listline=-1;              /* force a #line directive when changing the file */
  sc_is_utf8=(short)scan_utf8(inpf,candidate);
  return TRUE;
}

SC_FUNC int plungequalifiedfile(char *name)
{
  return enter_include(name,NULL,FALSE,NULL,NULL);
}

static int find_and_enter_include(char *name,int try_currentpath,int try_includepaths,const char *marker)
{
  char selected[_MAX_PATH+6];
  const char *parent=inpfname;
  size_t length=strlen(name),parent_length=0,slot;
  unsigned char mode=(try_currentpath ? 1 : 0) | (try_includepaths ? 2 : 0) | (pc_compat ? 4 : 0);
  include_result *entry;
  int result=FALSE,cacheable=TRUE,direct_path;
  PC_PROFILE_BEGIN(inc_search);
  PC_PROFILE_BEGIN(inc_miss);

  direct_path=name[0]==DIRSEP_CHAR;
  #if DIRSEP_CHAR=='\\'
    direct_path=direct_path || name[0]=='/' || (name[0]!='\0' && name[1]==':');
  #else
    direct_path=direct_path || (pc_compat && name[0]=='\\');
  #endif

  if (try_currentpath && !direct_path) {
    const char *end=strrchr(parent,DIRSEP_CHAR);
    #if DIRSEP_CHAR=='\\'
    {
      const char *slash=strrchr(parent,'/');
    #else
    if (pc_compat) {
      const char *slash=strrchr(parent,'\\');
    #endif
      if (slash!=NULL && (end==NULL || slash>end))
        end=slash;
    }
    if (end!=NULL)
      parent_length=(size_t)(end-parent)+1;
  }

  slot=murmurhash2_aligned(name,(int)length,
                         parent_length ? murmurhash2_aligned(parent,(int)parent_length,mode) : mode)
       & (INCLUDE_CACHE_SLOTS-1);
  entry=include_cache[slot];
  if (entry!=NULL && entry->mode==mode && entry->name_length==length
      && entry->parent_length==parent_length && memcmp(entry->text,name,length)==0
      && (parent_length==0 || memcmp(entry->text+length,parent,parent_length)==0)) {
    PC_PROFILE_BEGIN(inc_cache);
    if (entry->found) {
      result=enter_include(entry->text+length+parent_length,marker,TRUE,NULL,NULL);
      if (result) {
        PC_PROFILE_END(inc_cache,1);
        PC_PROFILE_END(inc_search,1);
        return TRUE;
      }
    } else {
      PC_PROFILE_END(inc_cache,1);
      PC_PROFILE_END(inc_miss,1);
      PC_PROFILE_END(inc_search,1);
      return FALSE;
    }
    PC_PROFILE_END(inc_cache,0);
  }

  /* Quoted includes prefer the directory of the file that names them. */
  if (try_currentpath || direct_path) {
    if (parent_length>0 && parent_length+length<sizeof selected) {
      char path[sizeof selected];
      PC_PROFILE_BEGIN(inc_parent);
      memcpy(path,parent,parent_length);
      memcpy(path+parent_length,name,length+1);
      result=enter_include(path,marker,FALSE,selected,&cacheable);
      PC_PROFILE_END(inc_parent,result);
    }
    if (!result) {
      PC_PROFILE_BEGIN(inc_cwd);
      result=enter_include(name,marker,FALSE,selected,&cacheable);
      PC_PROFILE_END(inc_cwd,result);
    }
  }
  if (try_includepaths && !direct_path) {
    int i;
    const char *directory;
    for (i=0; !result && (directory=get_path(i))!=NULL; i++) {
      char path[sizeof selected];
      size_t directory_length=strlen(directory);
      if (directory_length+length>=sizeof path)
        continue;
      PC_PROFILE_BEGIN(inc_path);
      memcpy(path,directory,directory_length);
      memcpy(path+directory_length,name,length+1);
      result=enter_include(path,marker,FALSE,selected,&cacheable);
      PC_PROFILE_END(inc_path,result);
    }
  }

  free(include_cache[slot]);
  include_cache[slot]=NULL;
  if (cacheable && length<=USHRT_MAX && parent_length<=USHRT_MAX) {
    size_t selected_length=result ? strlen(selected)+1 : 0;
    entry=(include_result*)malloc(sizeof(*entry)+length+parent_length+selected_length);
    if (entry!=NULL) {
      entry->name_length=(unsigned short)length;
      entry->parent_length=(unsigned short)parent_length;
      entry->mode=mode;
      entry->found=(unsigned char)result;
      memcpy(entry->text,name,length);
      if (parent_length!=0)
        memcpy(entry->text+length,parent,parent_length);
      if (selected_length!=0)
        memcpy(entry->text+length+parent_length,selected,selected_length);
      include_cache[slot]=entry;
      include_cache_used=TRUE;
    }
  }
  if (!result)
    PC_PROFILE_END(inc_miss,1);
  PC_PROFILE_END(inc_search,1);
  return result;
}

SC_FUNC int plungefile(char *name,int try_currentpath,int try_includepaths)
{
  return find_and_enter_include(name,try_currentpath,try_includepaths,NULL);
}

static void check_empty(const unsigned char *lptr)
{
  /* verifies that the string contains only whitespace */
  while (*lptr<=' ' && *lptr!='\0')
    lptr++;
  if (*lptr!='\0')
    error(38);          /* extra characters on line */
}

/*  doinclude
 *
 *  Gets the name of an include file, pushes the old file on the stack and
 *  sets some options. This routine doesn't use lex(), since lex() doesn't
 *  recognize file names (and directories).
 *
 *  Global references: inpf     (altered)
 *                     inpfname (altered)
 *                     fline    (altered)
 *                     lptr     (altered)
 */
static void doinclude(int silent)
{
  char name[_MAX_PATH+6];
  char symname[sNAMEMAX+1];
  char c;
  int i, result;
  const char *marker=NULL;

  while (*lptr<=' ' && *lptr!='\0')         /* skip leading whitespace */
    lptr++;
  if (*lptr=='<' || *lptr=='\"'){
    c=(char)((*lptr=='\"') ? '\"' : '>');   /* termination character */
    lptr++;
    while (*lptr<=' ' && *lptr!='\0')       /* skip whitespace after quote */
      lptr++;
  } else {
    c='\0';
  } /* if */

  i=0;
  while (*lptr!=c && *lptr!='\0' && i<sizeof name - 1)  /* find the end of the string */
    name[i++]=*lptr++;
  while (i>0 && name[i-1]<=' ')
    i--;                        /* strip trailing whitespace */
  assert(i>=0 && i<sizeof name);
  name[i]='\0';                 /* zero-terminate the string */

  if (*lptr!=c) {               /* verify correct string termination */
    error(37);                  /* invalid string */
    return;
  } /* if */
  if (c!='\0')
    check_empty(lptr+1);        /* verify that the rest of the line is whitespace */

  if (i==0) {
    error(37);
    return;
  }
  if (pc_compat && i<=sNAMEMAX-(int)(sizeof "_inc_"-1)
      && strpbrk(name,"/\\:")==NULL) {
    strcpy(symname,"_inc_");
    strcat(symname,name);
    marker=symname;
  }

  result=find_and_enter_include(name,(c!='>'),TRUE,marker);
  if (!result && !silent)
    error(100,name);
}

/*  readline
 *
 *  Reads in a new line from the input file pointed to by "inpf". readline()
 *  concatenates lines that end with a \ with the next line. If no more data
 *  can be read from the file, readline() attempts to pop off the previous file
 *  from the stack. If that fails too, it sets "freading" to 0.
 *
 *  Global references: inpf,fline,inpfname,freading,icomment (altered)
 */
static void readline(unsigned char *line)
{
  int num,cont;
  unsigned char *ptr;

  if (lptr==term_expr)
    return;
  num=sLINEMAX;
  cont=FALSE;
  do {
    if (inpf==NULL || pc_eofsrc(inpf)) {
      if (cont)
        error(49);        /* invalid line continuation */
      if (include_stack==NULL) {
        freading=FALSE;
        *line='\0';
        if (iflevel>0)
          error(1,"#endif","-end of file-");
        else if (icomment!=0)
          error(1,"*/","-end of file-");
        return;
      } else {
        include_frame *frame=include_stack;
        /* Legacy includes may leave a condition open to guard the rest of the file. */
        if (!pc_compat && inpf!=NULL && iflevel>include_if_base)
          error(1,"#endif","-end of file-");
        if (icomment!=0)
          error(1,"*/","-end of file-");
        if (inpf!=NULL)
          pc_closesrc(inpf);
        iflevel=skiplevel=include_if_base;
        include_if_base=frame->if_base;
        fline=frame->line;
        fcurrent=frame->file_number;
        icomment=frame->comment;
        sc_is_utf8=frame->utf8;
        curlibrary=frame->library;
        free(inpfname);
        inpfname=frame->name;
        inpf=frame->file;
        include_stack=frame->previous;
        free(frame);
        insert_dbgfile(inpfname);
        setfiledirect(inpfname);
        listline=-1;
      }
    }

    if (pc_readsrc(inpf,line,num)==NULL) {
      *line='\0';     /* delete line */
      cont=FALSE;
    } else {
      /* check whether to erase leading spaces */
      if (cont) {
        unsigned char *ptr=line;
        while (*ptr<=' ' && *ptr!='\0')
          ptr++;
        if (ptr!=line)
          memmove(line,ptr,strlen((char*)ptr)+1);
      } /* if */
      cont=FALSE;
      /* check whether a full line was read */
      if (strchr((char*)line,'\n')==NULL && !pc_eofsrc(inpf))
        error(75);      /* line too long */
      /* check if the next line must be concatenated to this line */
      if ((ptr=(unsigned char*)strchr((char*)line,'\n'))==NULL)
        ptr=(unsigned char*)strchr((char*)line,'\r');
      if (ptr!=NULL && ptr>line) {
        assert(*(ptr+1)=='\0'); /* '\n' or '\r' should be last in the string */
        while (ptr>line && *ptr<=' ')
          ptr--;        /* skip trailing whitespace */
        if (*ptr=='\\') {
          cont=TRUE;
          /* set '\a' at the position of '\\' to make it possible to check
           * for a line continuation in a single line comment (error 49)
           */
          *ptr++='\a';
          *ptr='\0';    /* erase '\n' (and any trailing whitespace) */
        } /* if */
      } /* if */
      num-=strlen((char*)line);
      line+=strlen((char*)line);
    } /* if */
    fline+=1;
    setlineconst(fline);
  } while (num>=0 && cont);
}

/*  stripcom
 *
 *  Replaces all comments from the line by space characters. It updates
 *  a global variable ("icomment") for multiline comments.
 *
 *  This routine also supports the C++ extension for single line comments.
 *  These comments are started with "//" and end at the end of the line.
 *
 *  The function also detects (and manages) "documentation comments". The
 *  global variable "icomment" is set to 2 for documentation comments.
 *
 *  Global references: icomment  (private to "stripcom")
 */
static void stripcomment(unsigned char *line)
{
  char c;
  char* continuation;
  #if !defined SC_LIGHT
    #define COMMENT_LIMIT 100
    #define COMMENT_MARGIN 40   /* length of the longest word */
    char comment[COMMENT_LIMIT+COMMENT_MARGIN];
    int commentidx=0;
    int skipstar=TRUE;
    static int prev_singleline=FALSE;
    int singleline=prev_singleline;

    prev_singleline=FALSE;  /* preset */
  #endif

  while (*line) {
    if (icomment!=0) {
      if (*line=='*' && *(line+1)=='/') {
        #if !defined SC_LIGHT
          if (icomment==2) {
            assert(commentidx<COMMENT_LIMIT+COMMENT_MARGIN);
            comment[commentidx]='\0';
            if (strlen(comment)>0)
              insert_docstring(comment);
          } /* if */
        #endif
        icomment=0;     /* comment has ended */
        *line=' ';      /* replace '*' and '/' characters by spaces */
        *(line+1)=' ';
        line+=2;
      } else {
        if (*line=='/' && *(line+1)=='*')
          error(216);   /* nested comment */
        #if !defined SC_LIGHT
          /* collect the comment characters in a string */
          if (icomment==2) {
            if (skipstar && ((*line!='\0' && *line<=' ') || *line=='*')) {
              /* ignore leading whitespace and '*' characters */
            } else if (commentidx<COMMENT_LIMIT+COMMENT_MARGIN-1) {
              comment[commentidx++]=(char)((*line!='\n') ? *line : ' ');
              if (commentidx>COMMENT_LIMIT && *line!='\0' && *line<=' ') {
                comment[commentidx]='\0';
                insert_docstring(comment);
                commentidx=0;
              } /* if */
              skipstar=FALSE;
            } /* if */
          } /* if */
        #endif
        *line=' ';      /* replace comments by spaces */
        line+=1;
      } /* if */
    } else {
      if (*line=='/' && *(line+1)=='*'){
        icomment=1;     /* start comment */
        #if !defined SC_LIGHT
          /* there must be two "*" behind the slash and then white space */
          if (*(line+2)=='*' && *(line+3)<=' ') {
            /* if we are not in a function, we must attach the previous block
             * to the global documentation
             */
            if (curfunc==NULL && get_docstring(0)!=NULL)
              sc_attachdocumentation(NULL);
            icomment=2; /* documentation comment */
          } /* if */
          commentidx=0;
          skipstar=TRUE;
        #endif
        *line=' ';      /* replace '/' and '*' characters by spaces */
        *(line+1)=' ';
        line+=2;
        if (icomment==2)
          *line++=' ';
      } else if (*line=='/' && *(line+1)=='/'){  /* comment to end of line */
        continuation=(char*)line;
        while ((continuation=strchr(continuation,'\a'))!=NULL){
          /* don't give the error if the next line is also commented out.
             it is quite annoying to get an error for commenting out a define using:
             
             // 
             // #define LONG_MACRO\
             //             did span \
             //             multiple lines
             // 
          */
          while (*continuation<=' ' && *continuation!='\0')
            continuation++;             /* skip whitespace */
          if (*continuation!='/' || *(continuation+1)!='/') {
            error(49);    /* invalid line continuation */
            break;
          }
        }
        #if !defined SC_LIGHT
          if (*(line+2)=='/' && *(line+3)<=' ') {
            /* documentation comment */
            char *str=(char*)line+3;
            char *end;
            while (*str<=' ' && *str!='\0')
              str++;    /* skip leading whitespace */
            if ((end=strrchr(str,'\n'))!=NULL)
              *end='\0';/* erase trailing '\n' */
            /* if there is a disjunct block, we may need to attach the previous
             * block to the global documentation
             */
            if (!singleline && curfunc==NULL && get_docstring(0)!=NULL)
              sc_attachdocumentation(NULL);
            insert_docstring(str);
            prev_singleline=TRUE;
          } /* if */
        #endif
        *line++='\n';   /* put "newline" at first slash */
        *line='\0';     /* put "zero-terminator" at second slash */
      } else {
        if (*line=='\"' || *line=='\''){        /* leave literals unaltered */
          c=*line;      /* ending quote, single or double */
          line+=1;
          while ((*line!=c || *(line-1)==sc_ctrlchar) && *line!='\0')
            line+=1;
          line+=1;      /* skip final quote */
        } else {
          line+=1;
        } /* if */
      } /* if */
    } /* if */
  } /* while */
  #if !defined SC_LIGHT
    if (icomment==2) {
      assert(commentidx<COMMENT_LIMIT+COMMENT_MARGIN);
      comment[commentidx]='\0';
      if (strlen(comment)>0)
        insert_docstring(comment);
    } /* if */
  #endif
}

/*  btoi
 *
 *  Attempts to interpret a numeric symbol as a boolean value. On success
 *  it returns the number of characters processed (so the line pointer can be
 *  adjusted) and the value is stored in "val". Otherwise it returns 0 and
 *  "val" is garbage.
 *
 *  A boolean value must start with "0b"
 */
static int btoi(cell *val,const unsigned char *curptr)
{
  const unsigned char *ptr;

  *val=0;
  ptr=curptr;
  if (*ptr=='0' && *(ptr+1)=='b') {
    ptr+=2;
    while (*ptr=='0' || *ptr=='1' || *ptr=='_') {
      if (*ptr!='_')
        *val=(*val<<1) | (*ptr-'0');
      ptr++;
    } /* while */
  } else {
    return 0;
  } /* if */
  if (alphanum(*ptr))   /* number must be delimited by non-alphanumeric char */
    return 0;
  else
    return (int)(ptr-curptr);
}

/*  dtoi
 *
 *  Attempts to interpret a numeric symbol as a decimal value. On success
 *  it returns the number of characters processed and the value is stored in
 *  "val". Otherwise it returns 0 and "val" is garbage.
 */
static int dtoi(cell *val,const unsigned char *curptr)
{
  const unsigned char *ptr;

  *val=0;
  ptr=curptr;
  if (!isdigit(*ptr))   /* should start with digit */
    return 0;
  while (isdigit(*ptr) || *ptr=='_') {
    if (*ptr!='_')
      *val=(*val*10)+(*ptr-'0');
    ptr++;
  } /* while */
  if (alphanum(*ptr))   /* number must be delimited by non-alphanumerical */
    return 0;
  if (*ptr=='.' && isdigit(*(ptr+1)))
    return 0;           /* but a fractional part must not be present */
  return (int)(ptr-curptr);
}

/*  htoi
 *
 *  Attempts to interpret a numeric symbol as a hexadecimal value. On
 *  success it returns the number of characters processed and the value is
 *  stored in "val". Otherwise it return 0 and "val" is garbage.
 */
static int htoi(cell *val,const unsigned char *curptr)
{
  const unsigned char *ptr;

  *val=0;
  ptr=curptr;
  if (!isdigit(*ptr))   /* should start with digit */
    return 0;
  if (*ptr=='0' && *(ptr+1)=='x') {     /* C style hexadecimal notation */
    ptr+=2;
    while (ishex(*ptr) || *ptr=='_') {
      if (*ptr!='_') {
        assert(ishex(*ptr));
        *val= *val<<4;
        if (isdigit(*ptr))
          *val+= (*ptr-'0');
        else
          *val+= (tolower(*ptr)-'a'+10);
      } /* if */
      ptr++;
    } /* while */
  } else {
    return 0;
  } /* if */
  if (alphanum(*ptr))
    return 0;
  else
    return (int)(ptr-curptr);
}

#if defined __GNUC__
static double pow10(double value)
{
  double res=1.0;
  while (value>=4) {
    res*=10000.0;
    value-=5;
  } /* while */
  while (value>=2) {
    res*=100.0;
    value-=2;
  } /* while */
  while (value>=1) {
    res*=10.0;
    value-=1;
  } /* while */
  return res;
}
#endif

/*  ftoi
 *
 *  Attempts to interpret a numeric symbol as a rational number, either as
 *  IEEE 754 single/double precision floating point or as a fixed point integer.
 *  On success it returns the number of characters processed and the value is
 *  stored in "val". Otherwise it returns 0 and "val" is unchanged.
 *
 *  Pawn has stricter definition for rational numbers than most:
 *  o  the value must start with a digit; ".5" is not a valid number, you
 *     should write "0.5"
 *  o  a period must appear in the value, even if an exponent is given; "2e3"
 *     is not a valid number, you should write "2.0e3"
 *  o  at least one digit must follow the period; "6." is not a valid number,
 *     you should write "6.0"
 */
static int ftoi(cell *val,const unsigned char *curptr)
{
  const unsigned char *ptr;
  double fnum,ffrac,fmult;
  unsigned long dnum,dbase;
  int i, ignore;

  assert(rational_digits>=0 && rational_digits<9);
  for (i=0,dbase=1; i<rational_digits; i++)
    dbase*=10;
  fnum=0.0;
  dnum=0L;
  ptr=curptr;
  if (!isdigit(*ptr))   /* should start with digit */
    return 0;
  while (isdigit(*ptr) || *ptr=='_') {
    if (*ptr!='_') {
      fnum=(fnum*10.0)+(*ptr-'0');
      dnum=(dnum*10L)+(*ptr-'0')*dbase;
    } /* if */
    ptr++;
  } /* while */
  if (*ptr!='.')
    return 0;           /* there must be a period */
  ptr++;
  if (!isdigit(*ptr))   /* there must be at least one digit after the dot */
    return 0;
  ffrac=0.0;
  fmult=1.0;
  ignore=FALSE;
  while (isdigit(*ptr) || *ptr=='_') {
    if (*ptr!='_') {
      ffrac=(ffrac*10.0)+(*ptr-'0');
      fmult=fmult/10.0;
      dbase /= 10L;
      dnum += (*ptr-'0')*dbase;
      if (dbase==0L && sc_rationaltag && rational_digits>0 && !ignore) {
        error(222);     /* number of digits exceeds rational number precision */
        ignore=TRUE;
      } /* if */
    } /* if */
    ptr++;
  } /* while */
  fnum += ffrac*fmult;  /* form the number so far */
  if (*ptr=='e') {      /* optional fractional part */
    int exp,sign;
    ptr++;
    if (*ptr=='-') {
      sign=-1;
      ptr++;
    } else {
      sign=1;
    } /* if */
    if (!isdigit(*ptr)) /* 'e' should be followed by a digit */
      return 0;
    exp=0;
    while (isdigit(*ptr)) {
      exp=(exp*10)+(*ptr-'0');
      ptr++;
    } /* while */
    #if defined __GNUC__
      fmult=pow10(exp*sign);
    #else
      fmult=pow(10,exp*sign);
    #endif
    fnum *= fmult;
    dnum *= (unsigned long)(fmult+0.5);
  } /* if */

  /* decide how to store the number */
  if (sc_rationaltag==0) {
    error(70);          /* rational number support was not enabled */
    *val=0;
  } else if (rational_digits==0) {
    /* floating point */
    #if PAWN_CELL_SIZE==32
      float value=(float)fnum;
      *val=*((cell *)&value);
      #if !defined NDEBUG
        /* I assume that the C/C++ compiler stores "float" values in IEEE 754
         * format (as mandated in the ANSI standard). Test this assumption
         * anyway.
         * Note: problems have been reported with GCC 3.2.x, version 3.3.x works.
         */
        { float test1 = 0.0, test2 = 50.0, test3 = -50.0;
          uint32_t bit = 1;
          /* test 0.0 == all bits 0 */
          assert(*(uint32_t*)&test1==0x00000000L);
          /* test sign & magnitude format */
          assert(((*(uint32_t*)&test2) ^ (*(uint32_t*)&test3)) == (bit << (PAWN_CELL_SIZE-1)));
          /* test a known value */
          assert(*(uint32_t*)&test2==0x42480000L);
        }
      #endif
    #elif PAWN_CELL_SIZE==64
      *val=*((cell *)&fnum);
      #if !defined NDEBUG
        /* I assume that the C/C++ compiler stores "double" values in IEEE 754
         * format (as mandated in the ANSI standard).
         */
        { float test1 = 0.0, test2 = 50.0, test3 = -50.0;
          uint64_t bit = 1;
          /* test 0.0 == all bits 0 */
          assert(*(uint64_t*)&test1==0x00000000L);
          /* test sign & magnitude format */
          assert(((*(uint64_t*)&test2) ^ (*(uint64_t*)&test3)) == (bit << (PAWN_CELL_SIZE-1)));
        }
      #endif
    #else
      #error Unsupported cell size
    #endif
  } else {
    /* fixed point */
    *val=(cell)dnum;
  } /* if */

  return (int)(ptr-curptr);
}

/*  number
 *
 *  Reads in a number (binary, decimal or hexadecimal). It returns the number
 *  of characters processed or 0 if the symbol couldn't be interpreted as a
 *  number (in this case the argument "val" remains unchanged). This routine
 *  relies on the 'early dropout' implementation of the logical or (||)
 *  operator.
 *
 *  Note: the routine doesn't check for a sign (+ or -). The - is checked
 *        for at "hier2()" (in fact, it is viewed as an operator, not as a
 *        sign) and the + is invalid (as in K&R C, and unlike ANSI C).
 */
static int number(cell *val,const unsigned char *curptr)
{
  int i;
  cell value;

  if ((i=btoi(&value,curptr))!=0      /* binary? */
      || (i=htoi(&value,curptr))!=0   /* hexadecimal? */
      || (i=dtoi(&value,curptr))!=0)  /* decimal? */
  {
    *val=value;
    return i;
  } else {
    return 0;                      /* else not a number */
  } /* if */
}

static void chrcat(char *str,char chr)
{
  str=strchr(str,'\0');
  *str++=chr;
  *str='\0';
}

static int preproc_expr(cell *val,int *tag)
{
  int result;
  int index;
  cell code_index;
  char *term;

  /* Disable staging; it should be disabled already because
   * expressions may not be cut off half-way between conditional
   * compilations. Reset the staging index, but keep the code
   * index.
   */
  if (stgget(&index,&code_index)) {
    error(57);                          /* unfinished expression */
    stgdel(0,code_index);
    stgset(FALSE);
  } /* if */
  assert((lptr-pline)<(int)strlen((char*)pline));   /* lptr must point inside the string */
  #if !defined NO_DEFINE
    /* preprocess the string */
    substallpatterns(pline,sLINEMAX);
    assert((lptr-pline)<(int)strlen((char*)pline)); /* lptr must STILL point inside the string */
  #endif
  /* append a special symbol to the string, so the expression
   * analyzer won't try to read a next line when it encounters
   * an end-of-line
   */
  assert(strlen((char*)pline)<sLINEMAX);
  term=strchr((char*)pline,'\0');
  assert(term!=NULL);
  chrcat((char*)pline,PREPROC_TERM);    /* the "DEL" code (see SC.H) */
  result=constexpr(val,tag,NULL);       /* get value (or 0 on error) */
  *term='\0';                           /* erase the token (if still present) */
  lexclr(FALSE);                        /* clear any "pushed" tokens */
  return result;
}

/* getstring
 * Returns returns a pointer behind the closing quote or to the other
 * character that caused the input to be ended.
 */
static const unsigned char *getstring(unsigned char *dest,int max,const unsigned char *line)
{
  assert(dest!=NULL && line!=NULL);
  *dest='\0';
  while (*line<=' ' && *line!='\0')
    line++;             /* skip whitespace */
  if (*line=='"') {
    int len=0;
    line++;             /* skip " */
    while (*line!='"' && *line!='\0') {
      if (len<max-1)
        dest[len++]=*line;
      line++;
    } /* if */
    dest[len]='\0';
    if (*line=='"')
      line++;           /* skip closing " */
    else
      error(37);        /* invalid string */
  } else {
    error(37);          /* invalid string */
  } /* if */
  return line;
}

/*  strdupwithouta
 *
 *  Duplicate a string, stripping out `\a`s.
 */
static char* strdupwithouta(const char* sourcestring)
{
  char* result=strdup(sourcestring);
  char* a=result;
  if (result==NULL) {
    return NULL;
  }
  while ((a=strchr(a,'\a'))!=NULL) {
    *a=' ';
  }
  return result;
}

enum {
  CMD_NONE,
  CMD_TERM,
  CMD_EMPTYLINE,
  CMD_CONDFALSE,
  CMD_INCLUDE,
  CMD_DEFINE,
  CMD_IF,
  CMD_DIRECTIVE,
};

/*  command
 *
 *  Recognizes the compiler directives. The function returns:
 *     CMD_NONE         the line must be processed
 *     CMD_TERM         a pending expression must be completed before processing further lines
 *     Other value: the line must be skipped, because:
 *     CMD_CONDFALSE    false "#if.." code
 *     CMD_EMPTYLINE    line is empty
 *     CMD_INCLUDE      the line contains a #include directive
 *     CMD_DEFINE       the line contains a #subst directive
 *     CMD_IF           the line contains a #if/#else/#endif directive
 *     CMD_DIRECTIVE    the line contains some other compiler directive
 *
 *  Global variables: iflevel, ifstack (altered)
 *                    lptr      (altered)
 */
void parsesingleoption(char *argv);

static int command(void)
{
  int tok,ret;
  cell val;
  char *str;
  int index;
  cell code_index;

  while (*lptr<=' ' && *lptr!='\0')
    lptr+=1;
  if (*lptr=='\0')
    return CMD_EMPTYLINE;       /* empty line */
  if (*lptr!='#')
    return SKIPPING ? CMD_CONDFALSE : CMD_NONE; /* it is not a compiler directive */
  /* compiler directive found */
  indent_nowarn=TRUE;           /* allow loose indentation" */
  lexclr(FALSE);                /* clear any "pushed" tokens */
  /* on a pending expression, force to return a silent ';' token and force to
   * re-read the line
   */
  if (!sc_needsemicolon && stgget(&index,&code_index)) {
    lptr=term_expr;
    return CMD_TERM;
  } /* if */
  tok=lex(&val,&str);
  ret=SKIPPING ? CMD_CONDFALSE : CMD_DIRECTIVE;  /* preset 'ret' to CMD_DIRECTIVE (most common case) */
  switch (tok) {
  case tpIF:                    /* conditional compilation */
    ret=CMD_IF;
    assert(iflevel>=0);
    if (iflevel>=sCOMP_STACK)
      error(102,"Conditional compilation stack"); /* table overflow */
    iflevel++;
    if (SKIPPING)
      break;                    /* break out of switch */
    skiplevel=iflevel;
    preproc_expr(&val,NULL);    /* get value (or 0 on error) */
    ifstack[iflevel-1]=(char)(val ? PARSEMODE : SKIPMODE);
    check_empty(lptr);
    break;
  case tpELSE:
  case tpELSEIF:
    ret=CMD_IF;
    assert(iflevel>=0);
    if (iflevel==include_if_base) {
      error(26);                /* no matching #if */
      errorset(sRESET,0);
    } else {
      /* check for earlier #else */
      if ((ifstack[iflevel-1] & HANDLED_ELSE)==HANDLED_ELSE) {
        if (tok==tpELSEIF)
          error(61);            /* #elseif directive may not follow an #else */
        else
          error(60);            /* multiple #else directives between #if ... #endif */
        errorset(sRESET,0);
      } else {
        assert(iflevel>0);
        /* if there has been a "parse mode" on this level, set "skip mode",
         * otherwise, clear "skip mode"
         */
        if ((ifstack[iflevel-1] & PARSEMODE)==PARSEMODE) {
          /* there has been a parse mode already on this level, so skip the rest */
          ifstack[iflevel-1] |= (char)SKIPMODE;
          /* if we were already skipping this section, allow expressions with
           * undefined symbols; otherwise check the expression to catch errors
           */
          if (tok==tpELSEIF) {
            if (skiplevel==iflevel)
              preproc_expr(&val,NULL);  /* get, but ignore the expression */
            else
              lptr=(const unsigned char *)strchr((const char *)lptr,'\0');
          } /* if */
        } else {
          /* previous conditions were all FALSE */
          if (tok==tpELSEIF) {
            /* if we were already skipping this section, allow expressions with
             * undefined symbols; otherwise check the expression to catch errors
             */
            if (skiplevel==iflevel) {
              preproc_expr(&val,NULL);  /* get value (or 0 on error) */
            } else {
              lptr=(const unsigned char *)strchr((const char *)lptr,'\0');
              val=0;
            } /* if */
            ifstack[iflevel-1]=(char)(val ? PARSEMODE : SKIPMODE);
          } else {
            /* a simple #else, clear skip mode */
            ifstack[iflevel-1] &= (char)~SKIPMODE;
          } /* if */
        } /* if */
      } /* if */
    } /* if */
    check_empty(lptr);
    break;
  case tpENDIF:
    ret=CMD_IF;
    if (iflevel==include_if_base) {
      error(26);        /* no matching "#if" */
      errorset(sRESET,0);
    } else {
      iflevel--;
      if (iflevel<skiplevel)
        skiplevel=iflevel;
    } /* if */
    check_empty(lptr);
    break;
  case tINCLUDE:                /* #include directive */
  case tpTRYINCLUDE:
    ret=CMD_INCLUDE;
    if (!SKIPPING)
      doinclude(tok==tpTRYINCLUDE);
    break;
  case tpFILE:
    if (!SKIPPING) {
      char pathname[_MAX_PATH];
      lptr=getstring((unsigned char*)pathname,sizeof pathname,lptr);
      if (strlen(pathname)>0) {
        free(inpfname);
        inpfname=duplicatestring(pathname);
        if (inpfname==NULL)
          error(103);           /* insufficient memory */
        insert_dbgfile(inpfname);
      } /* if */
    } /* if */
    check_empty(lptr);
    break;
  case tpLINE:
    if (!SKIPPING) {
      if (lex(&val,&str)!=tNUMBER)
        error(8);               /* invalid/non-constant expression */
      fline=(int)val;
    } /* if */
    check_empty(lptr);
    break;
  case tpASSERT:
    if (!SKIPPING && (sc_debug & sCHKBOUNDS)!=0) {
      for (str=(char*)lptr; *str<=' ' && *str!='\0'; str++)
        /* nothing */;          /* save start of expression */
      preproc_expr(&val,NULL);  /* get constant expression (or 0 on error) */
      if (!val)
        error(110,str);         /* assertion failed */
      check_empty(lptr);
    } /* if */
    break;
  case tpPRAGMA:
    if (!SKIPPING) {
      if (lex(&val,&str)==tSYMBOL) {
        if (strcmp(str,"amxlimit")==0) {
          preproc_expr(&pc_amxlimit,NULL);
        } else if (strcmp(str,"amxram")==0) {
          preproc_expr(&pc_amxram,NULL);
        } else if (strcmp(str,"codepage")==0) {
          char name[sNAMEMAX+1];
          while (*lptr<=' ' && *lptr!='\0')
            lptr++;
          if (*lptr=='"') {
            lptr=getstring((unsigned char*)name,sizeof name,lptr);
          } else {
            int i;
            for (i=0; i<sNAMEMAX && alphanum(*lptr); i++,lptr++)
              name[i]=*lptr;
            name[i]='\0';
            if (alphanum(*lptr)) {
              error(93,sNAMEMAX);
              break;
            }
          } /* if */
          if (!cp_set(name))
            error(108);         /* codepage mapping file not found */
        } else if (strcmp(str,"compress")==0) {
          cell val;
          preproc_expr(&val,NULL);
          sc_compress=(int)val; /* switch code packing on/off */
        } else if (strcmp(str,"ctrlchar")==0) {
          while (*lptr<=' ' && *lptr!='\0')
            lptr++;
          if (*lptr=='\0') {
            sc_ctrlchar=sc_ctrlchar_org;
          } else {
            if (lex(&val,&str)!=tNUMBER)
              error(27);          /* invalid character constant */
            sc_ctrlchar=(char)val;
          } /* if */
        } else if (strcmp(str,"deprecated")==0) {
          /* remove leading whitespace */
          while (*lptr<=' ' && *lptr!='\0')
            lptr++;
          pc_deprecate=strdupwithouta((const char *)lptr);
          if (pc_deprecate!=NULL) {
            char *ptr=pc_deprecate+strlen(pc_deprecate)-1;
            /* remove trailing whitespace */
            while (ptr>=pc_deprecate && *ptr<= ' ')
              *ptr--='\0';
          } else {
            error(103); /* insufficient memory */
          } /* if */
          lptr=(unsigned char*)strchr((char*)lptr,'\0'); /* skip to end (ignore "extra characters on line") */
        } else if (strcmp(str,"dynamic")==0) {
          preproc_expr(&pc_stksize,NULL);
        } else if (strcmp(str,"library")==0) {
          char name[sNAMEMAX+1];
          while (*lptr<=' ' && *lptr!='\0')
            lptr++;
          if (*lptr=='"') {
            lptr=getstring((unsigned char*)name,sizeof name,lptr);
          } else {
            int i;
            for (i=0; i<sNAMEMAX && (alphanum(*lptr) || *lptr=='-'); i++,lptr++)
              name[i]=*lptr;
            name[i]='\0';
            if (alphanum(*lptr) || *lptr=='-') {
              error(93,sNAMEMAX);
              break;
            }
          } /* if */
          if (strlen(name)==0) {
            curlibrary=NULL;
          } else if (strcmp(name,"-")==0) {
            pc_addlibtable=FALSE;
          } else {
            /* add the name if it does not yet exist in the table */
            if (find_constval(&libname_tab,name,0)==NULL)
              curlibrary=append_constval(&libname_tab,name,0,0);
          } /* if */
        } else if (strcmp(str,"pack")==0) {
          cell val;
          preproc_expr(&val,NULL);      /* default = packed/unpacked */
          sc_packstr=(int)val;
        } else if (strcmp(str,"rational")==0) {
          char name[sNAMEMAX+1];
          cell digits=0;
          int i;
          /* first gather all information, start with the tag name */
          while (*lptr<=' ' && *lptr!='\0')
            lptr++;
          for (i=0; i<sNAMEMAX && alphanum(*lptr); i++,lptr++)
            name[i]=*lptr;
          name[i]='\0';
          if (alphanum(*lptr)) {
            error(93,sNAMEMAX);
            break;
          }
          /* then the precision (for fixed point arithmetic) */
          while (*lptr<=' ' && *lptr!='\0')
            lptr++;
          if (*lptr=='(') {
            preproc_expr(&digits,NULL);
            if (digits<=0 || digits>9) {
              error(68);        /* invalid rational number precision */
              digits=0;
            } /* if */
            if (*lptr==')')
              lptr++;
          } /* if */
          /* add the tag (make it public) and check the values */
          i=pc_addtag(name);
          exporttag(i);
          if (sc_rationaltag==0 || (sc_rationaltag==i && rational_digits==(int)digits)) {
            sc_rationaltag=i;
            rational_digits=(int)digits;
          } else {
            error(69);          /* rational number format already set, can only be set once */
          } /* if */
        } else if (strcmp(str,"semicolon")==0) {
          cell val;
          preproc_expr(&val,NULL);
          sc_needsemicolon=(int)val;
        } else if (strcmp(str,"tabsize")==0) {
          cell val;
          preproc_expr(&val,NULL);
          if (val>0)
            sc_tabsize=(int)val;
        } else if (strcmp(str,"align")==0) {
          sc_alignnext=TRUE;
        } else if (strcmp(str,"unused")==0 || strcmp(str,"unread")==0
                   || strcmp(str,"unwritten")==0 || strcmp(str,"nodestruct")==0) {
          char name[sNAMEMAX+1];
          int i,comma;
          int nodestruct=str[0]=='n';
          int read=(!nodestruct && str[2]!='w') ? uREAD : 0;
          int write=(!nodestruct && str[2]!='r') ? uWRITTEN : 0;
          symbol *sym;
          do {
            /* get the name */
            while (*lptr<=' ' && *lptr!='\0')
              lptr++;
            for (i=0; i<sNAMEMAX && alphanum(*lptr); i++,lptr++)
              name[i]=*lptr;
            name[i]='\0';
            if (alphanum(*lptr)) {
              error(93,sNAMEMAX);
              break;
            }
            /* get the symbol */
            sym=findloc(name);
            if (sym==NULL)
              sym=findglb(name,sSTATEVAR);
            if (sym!=NULL) {
              sym->usage |= nodestruct ? uNODESTRUCT : read;
              if (sym->ident==iVARIABLE || sym->ident==iREFERENCE
                  || sym->ident==iARRAY || sym->ident==iREFARRAY)
                sym->usage |= write;
            } else {
              error(17,name);     /* undefined symbol */
            } /* if */
            /* see if a comma follows the name */
            while (*lptr<=' ' && *lptr!='\0')
              lptr++;
            comma= (*lptr==',');
            if (comma)
              lptr++;
          } while (comma);
        } else if (strcmp(str,"naked")==0) {
          pc_naked=TRUE;
        } else if (strcmp(str,"warning")==0) {
          int ok=lex(&val,&str)==tSYMBOL;
          if (ok) {
            if (strcmp(str,"enable")==0) {
              cell val;
              do {
                preproc_expr(&val,NULL);
                pc_enablewarning(val,1);
              } while (*lptr!='\0');
            } else if (strcmp(str,"disable")==0) {
              cell val;
              do {
                preproc_expr(&val,NULL);
                pc_enablewarning(val,0);
              } while (*lptr!='\0');
            } else if (strcmp(str,"push")==0) {
              pc_pushwarnings();
            } else if (strcmp(str,"pop")==0) {
              pc_popwarnings();
            } else {
              ok=FALSE;
            }
          }
          if (!ok) {
            error(207);         /* unknown #pragma */
          }
        } else if (strcmp(str,"compat")==0) {
          cell val;
          symbol *sym;
          preproc_expr(&val,NULL);
          pc_compat=(int)val;   /* switch compatibility mode on/off */
          sym=findconst("__compat",NULL);
          assert(sym!=NULL);
          sym->addr=pc_compat;
        } else if (strcmp(str,"option")==0) {
          char name[sNAMEMAX+1];
          int i;
          /* first gather all information, start with the tag name */
          while (*lptr<=' ' && *lptr!='\0')
            lptr++;
          for (i=0; i<sNAMEMAX && *lptr>' '; i++,lptr++)
            name[i]=*lptr;
          name[i]='\0';
          if (*lptr>' ') {
            error(93,sNAMEMAX);
            break;
          }
          parsesingleoption(name);
        } else {
          error(207);           /* unknown #pragma */
        } /* if */
      } else {
        error(207);             /* unknown #pragma */
      } /* if */
      check_empty(lptr);
    } /* if */
    break;
  case tpENDINPUT:
  case tpENDSCRPT:
    if (!SKIPPING) {
      check_empty(lptr);
      assert(inpf!=NULL);
      if (inpf!=inpf_org)
        pc_closesrc(inpf);
      inpf=NULL;
    } /* if */
    break;
#if !defined NOEMIT
  case tpEMIT: {
    if (!SKIPPING) {
      /* write opcode to output file */
      char name[40];
      int i;
      insert_dbgline(fline);
      while (*lptr<=' ' && *lptr!='\0')
        lptr++;
      for (i=0; i<sizeof name-1 && (isalpha(*lptr) || *lptr=='.'); i++,lptr++)
        name[i]=(char)tolower(*lptr);
      name[i]='\0';
      stgwrite("\t");
      stgwrite(name);
      stgwrite(" ");
      code_idx+=opcodes(1);
      /* write parameter (if any) */
      while (*lptr<=' ' && *lptr!='\0')
        lptr++;
      if (*lptr!='\0') {
        symbol *sym;
        tok=lex(&val,&str);
        switch (tok) {
        case tNUMBER:
        case tRATIONAL:
          outval(val,FALSE);
          code_idx+=opargs(1);
          break;
        case tSYMBOL:
          sym=findloc(str);
          if (sym==NULL)
            sym=findglb(str,sSTATEVAR);
          if (sym==NULL || (sym->ident!=iFUNCTN && sym->ident!=iREFFUNC && (sym->usage & uDEFINE)==0)) {
            error(17,str);        /* undefined symbol */
          } else {
            if (sym->ident==iFUNCTN || sym->ident==iREFFUNC) {
              if ((sym->usage & uNATIVE)!=0) {
                /* reserve a SYSREQ id if called for the first time  */
                if (sc_status==statWRITE && (sym->usage & uREAD)==0 && sym->addr>=0)
                  sym->addr=ntv_funcid++;
                outval(sym->addr,FALSE);
              } else {
                /* normal function, write its name instead of the address
                 * so that the address will be resolved at assemble time
                 */
                stgwrite(".");
                stgwrite(sym->name);
              } /* if */
              /* mark function as "used" */
              /* do NOT mark it as written as that has a different meaning for
               * functions (marks them as "should return a value") */
              if (sc_status!=statSKIP)
                markusage(sym,uREAD);
            } else {
              outval(sym->addr,FALSE);
              /* mark symbol as "used", unknown whether for read or write */
              markusage(sym,uREAD | uWRITTEN);
            } /* if */
            code_idx+=opargs(1);
          } /* if */
          break;
        default: {
          extern char *sc_tokens[];/* forward declaration */
          char s2[33]="-";
          if ((char)tok=='-') {
            int current_token=lex(&val,&str);
            if (current_token==tNUMBER) {
              outval(-val,FALSE);
              code_idx+=opargs(1);
              break;
            } else if (current_token==tRATIONAL) {
              /* change the first bit to make float negative value */
              outval(val|((cell)1 << (PAWN_CELL_SIZE-1)),FALSE);
              code_idx+=opargs(1);
              break;
            } else {
              strcpy(s2+1, str);
              error(1,sc_tokens[tSYMBOL-tFIRST],s2);
              break;
            } /* if */
          } /* if */
          if (tok<256)
            sprintf(s2,"%c",(char)tok);
          else
            strcpy(s2,sc_tokens[tok-tFIRST]);
          error(1,sc_tokens[tSYMBOL-tFIRST],s2);
          break;
        } /* case */
        } /* switch */
      } /* if */
      stgwrite("\n");
      check_empty(lptr);
    } /* if */
    break;
  } /* case */
#endif
#if !defined NO_DEFINE
  case tpDEFINE: {
    ret=CMD_DEFINE;
    if (!SKIPPING) {
      char *pattern,*substitution;
      const unsigned char *start,*end;
      int count,prefixlen;
      stringpair *def;
      /* find the pattern to match */
      while (*lptr<=' ' && *lptr!='\0')
        lptr++;
      start=lptr;       /* save starting point of the match pattern */
      count=0;
      while (*lptr>' ' && *lptr!='\0') {
        litchar(&lptr,0); /* litchar() advances "lptr" and handles escape characters */
        count++;
      } /* while */
      end=lptr;
      /* check pattern to match */
      if (!alpha(*start)) {
        error(74);      /* pattern must start with an alphabetic character */
        break;
      } /* if */
      /* store matched pattern */
      pattern=(char*)malloc(count+1);
      if (pattern==NULL)
        error(103);     /* insufficient memory */
      lptr=start;
      count=0;
      while (lptr!=end) {
        assert(lptr<end);
        assert(*lptr!='\0');
        pattern[count++]=(char)litchar(&lptr,0);
      } /* while */
      pattern[count]='\0';
      /* special case, erase trailing variable, because it could match anything */
      if (count>=2 && isdigit(pattern[count-1]) && pattern[count-2]=='%')
        pattern[count-2]='\0';
      /* find substitution string */
      while (*lptr<=' ' && *lptr!='\0')
        lptr++;
      start=lptr;       /* save starting point of the match pattern */
      count=0;
      end=NULL;
      while (*lptr!='\0') {
        /* keep position of the start of trailing whitespace */
        if (*lptr<=' ') {
          if (end==NULL)
            end=lptr;
        } else {
          end=NULL;
        } /* if */
        count++;
        lptr++;
      } /* while */
      if (end==NULL)
        end=lptr;
      /* store matched substitution */
      substitution=(char*)malloc(count+1);  /* +1 for '\0' */
      if (substitution==NULL)
        error(103);     /* insufficient memory */
      lptr=start;
      count=0;
      while (lptr!=end) {
        assert(lptr<end);
        assert(*lptr!='\0');
        substitution[count++]=*lptr++;
      } /* while */
      substitution[count]='\0';
      /* check whether the definition already exists */
      for (prefixlen=0,start=(unsigned char*)pattern; alphanum(*start); prefixlen++,start++)
        /* nothing */;
      assert(prefixlen>0);
      if ((def=find_subst(pattern,prefixlen))!=NULL) {
        if (strcmp(def->first,pattern)!=0 || strcmp(def->second,substitution)!=0)
          error(201,pattern);   /* redefinition of macro (non-identical) */
        delete_subst(pattern,prefixlen);
      } /* if */
      /* add the pattern/substitution pair to the list */
      assert(strlen(pattern)>0);
      insert_subst(pattern,substitution,prefixlen);
      free(pattern);
      free(substitution);
    } /* if */
    break;
  } /* case */
  case tpUNDEF:
    if (!SKIPPING) {
      if (lex(&val,&str)==tSYMBOL) {
        ret=delete_subst(str,strlen(str));
        if (!ret) {
          /* also undefine normal constants */
          symbol *sym=findconst(str,NULL);
          if (sym!=NULL && (sym->usage & (uENUMROOT | uENUMFIELD))==0) {
            delete_symbol(&glbtab,sym);
            ret=TRUE;
          } /* if */
        } /* if */
        if (!ret)
          error(17,str);        /* undefined symbol */
      } else {
        error(20,str);          /* invalid symbol name */
      } /* if */
      check_empty(lptr);
    } /* if */
    break;
#endif
  case tpERROR:
  case tpWARNING:
    while (*lptr<=' ' && *lptr!='\0')
      lptr++;
    if (!SKIPPING) {
      char *usermsg=strdupwithouta((const char *)lptr);
      if (usermsg!=NULL) {
        size_t length=strlen(usermsg);
        while (length>0 && (unsigned char)usermsg[length-1]<=' ')
          length--;
        usermsg[length]='\0';
        if (tok==tpERROR)
          error(111,usermsg); /* user error */
        else
          error(237,usermsg); /* user warning */
        free(usermsg);
      } else {
        error(103); /* insufficient memory */
      } /* if */
    } /* if */
    break;
  default:
    if (!SKIPPING) {
      error(31);          /* unknown compiler directive */
      ret=CMD_NONE;  /* process as normal line */
    }
    litidx=0;       /* lexing an unknown directive can queue a string literal */
  } /* switch */
  return ret;
}

#if !defined NO_DEFINE
static int is_startstring(const unsigned char *string)
{
  if (*string=='\"' || *string=='\'')
    return TRUE;                        /* "..." */

  if (*string=='!') {
    string++;
    if (*string=='\"' || *string=='\'')
      return TRUE;                      /* !"..." */
    if (*string==sc_ctrlchar) {
      string++;
      if (*string=='\"' || *string=='\'')
        return TRUE;                    /* !\"..." */
    } /* if */
  } else if (*string==sc_ctrlchar) {
    string++;
    if (*string=='\"' || *string=='\'')
      return TRUE;                      /* \"..." */
    if (*string=='!') {
      string++;
      if (*string=='\"' || *string=='\'')
        return TRUE;                    /* \!"..." */
    } /* if */
  } /* if */

  return FALSE;
}

static const unsigned char *skipstring(const unsigned char *string)
{
  char endquote;
  int flags=0;

  while (*string=='!' || *string==sc_ctrlchar) {
    if (*string==sc_ctrlchar)
      flags=RAWMODE;
    string++;
  } /* while */

  endquote=*string;
  assert(endquote=='"' || endquote=='\'');
  string++;             /* skip open quote */
  while (*string!=endquote && *string!='\0')
    litchar(&string,flags);
  return string;
}

static const unsigned char *skippgroup(const unsigned char *string)
{
  int nest=0;
  char open=*string;
  char close;

  switch (open) {
  case '(':
    close=')';
    break;
  case '{':
    close='}';
    break;
  case '[':
    close=']';
    break;
  case '<':
    close='>';
    break;
  default:
    assert(0);
    close='\0';         /* only to avoid a compiler warning */
  }/* switch */

  string++;
  while (*string!=close || nest>0) {
    if (*string==open)
      nest++;
    else if (*string==close)
      nest--;
    else if (is_startstring(string))
      string=skipstring(string);
    if (*string=='\0')
      break;
    string++;
  } /* while */
  return string;
}

static char *strdel(char *str,size_t len)
{
  size_t length=strlen(str);
  if (len>length)
    len=length;
  memmove(str, str+len, length-len+1);  /* include EOS byte */
  return str;
}

static char *strins(char *dest,char *src,size_t srclen)
{
  size_t destlen=strlen(dest);
  assert(srclen<=strlen(src));
  memmove(dest+srclen, dest, destlen+1);/* include EOS byte */
  memcpy(dest, src, srclen);
  return dest;
}

static int substpattern(unsigned char *line,size_t buffersize,char *pattern,char *substitution)
{
  int prefixlen;
  const unsigned char *p,*s,*e;
  unsigned char *args[10];
  int match,arg,len,instring;

  memset(args,0,sizeof args);

  /* check the length of the prefix */
  for (prefixlen=0,s=(unsigned char*)pattern; alphanum(*s); prefixlen++,s++)
    /* nothing */;
  assert(prefixlen>0);
  assert(strncmp((char*)line,pattern,prefixlen)==0);

  /* pattern prefix matches; match the rest of the pattern, gather
   * the parameters
   */
  s=line+prefixlen;
  p=(unsigned char*)pattern+prefixlen;
  match=TRUE;         /* so far, pattern matches */
  while (match && *s!='\0' && *p!='\0') {
    if (*p=='%') {
      p++;            /* skip '%' */
      if (isdigit(*p)) {
        arg=*p-'0';
        assert(arg>=0 && arg<=9);
        p++;          /* skip parameter id */
        assert(*p!='\0');
        /* match the source string up to the character after the digit
         * (skipping strings in the process
         */
        e=s;
        while (*e!=*p && *e!='\0' && *e!='\n') {
          if (is_startstring(e))              /* skip strings */
            e=skipstring(e);
          else if (strchr("({[",*e)!=NULL)    /* skip parenthized groups */
            e=skippgroup(e);
          if (*e!='\0')
            e++;      /* skip non-alphapetic character (or closing quote of
                       * a string, or the closing paranthese of a group) */
        } /* while */
        /* store the parameter (overrule any earlier) */
        if (args[arg]!=NULL)
          free(args[arg]);
        len=(int)(e-s);
        args[arg]=(unsigned char*)malloc(len+1);
        if (args[arg]==NULL)
          error(103); /* insufficient memory */
        strlcpy((char*)args[arg],(char*)s,len+1);
        /* character behind the pattern was matched too */
        if (*e==*p) {
          s=e+1;
        } else if (*e=='\n' && *p==';' && *(p+1)=='\0' && !sc_needsemicolon) {
          s=e;    /* allow a trailing ; in the pattern match to end of line */
        } else {
          assert(*e=='\0' || *e=='\n');
          match=FALSE;
          s=e;
        } /* if */
        p++;
      } else {
        match=FALSE;
      } /* if */
    } else if (*p==';' && *(p+1)=='\0' && !sc_needsemicolon) {
      /* source may be ';' or end of the line */
      while (*s<=' ' && *s!='\0')
        s++;          /* skip white space */
      if (*s!=';' && *s!='\0')
        match=FALSE;
      p++;            /* skip the semicolon in the pattern */
    } else {
      cell ch;
      /* skip whitespace between two non-alphanumeric characters, except
       * for two identical symbols
       */
      assert((char*)p>pattern);
      if (!alphanum(*p) && *(p-1)!=*p)
        while (*s<=' ' && *s!='\0')
          s++;                  /* skip white space */
      ch=litchar(&p,0);         /* this increments "p" */
      if (*s!=ch)
        match=FALSE;
      else
        s++;                    /* this character matches */
    } /* if */
  } /* while */

  if (match && *p=='\0') {
    /* if the last character to match is an alphanumeric character, the
     * current character in the source may not be alphanumeric
     */
    assert(p>(unsigned char*)pattern);
    if (alphanum(*(p-1)) && alphanum(*s))
      match=FALSE;
  } /* if */

  if (match) {
    /* calculate the length of the substituted string */
    instring=0;
    for (e=(unsigned char*)substitution,len=0; *e!='\0'; e++) {
      if (*e=='%' && isdigit(*(e+1)) && !instring) {
        arg=*(e+1)-'0';
        assert(arg>=0 && arg<=9);
        if (args[arg]!=NULL)
          len+=strlen((char*)args[arg]);
        else
          len+=2;     /* copy '%' plus digit */
        e++;          /* skip %, digit is skipped later */
      } else {
        if (*e=='"')
          instring=!instring;
        len++;
      } /* if */
    } /* for */
    /* check length of the string after substitution */
    if (strlen((char*)line) + len - (int)(s-line) > buffersize) {
      error(75);      /* line too long */
    } else {
      /* substitute pattern */
      instring=0;
      strdel((char*)line,(int)(s-line));
      for (e=(unsigned char*)substitution,s=line; *e!='\0'; e++) {
        if (*e=='%' && isdigit(*(e+1)) && !instring) {
          arg=*(e+1)-'0';
          assert(arg>=0 && arg<=9);
          if (args[arg]!=NULL) {
            strins((char*)s,(char*)args[arg],strlen((char*)args[arg]));
            s+=strlen((char*)args[arg]);
          } else {
            error(236); /* parameter does not exist, incorrect #define pattern */
            strins((char*)s,(char*)e,2);
            s+=2;
          } /* if */
          e++;          /* skip %, digit is skipped later */
        } else {
          if (*e=='"')
            instring=!instring;
          strins((char*)s,(char*)e,1);
          s++;
        } /* if */
      } /* for */
    } /* if */
  } /* if */

  for (arg=0; arg<10; arg++)
    if (args[arg]!=NULL)
      free(args[arg]);

  return match;
}

static void substallpatterns(unsigned char *line,int buffersize)
{
  unsigned char *start, *end;
  int prefixlen;
  stringpair *subst;

  start=line;
  while (*start!='\0') {
    /* find the start of a prefix (skip all non-alphabetic characters),
     * also skip strings
     */
    while (!alpha(*start) && *start!='\0') {
      /* skip strings */
      if (is_startstring(start)) {
        start=(unsigned char *)skipstring(start);
        if (*start=='\0')
          break;        /* abort loop on error */
      } /* if */
      start++;          /* skip non-alphapetic character (or closing quote of a string) */
    } /* while */
    if (*start=='\0')
      break;            /* abort loop on error */
    /* if matching the operator "defined", skip it plus the symbol behind it */
    if (strncmp((char*)start,"defined",7)==0 && *(start+7)<=' ') {
      start+=7;         /* skip "defined" */
      /* skip white space & parantheses */
      while ((*start<=' ' && *start!='\0') || *start=='(')
        start++;
      /* skip the symbol behind it */
      while (alphanum(*start))
        start++;
      /* drop back into the main loop */
      continue;
    } /* if */
    /* get the prefix (length), look for a matching definition */
    prefixlen=0;
    end=start;
    while (alphanum(*end)) {
      prefixlen++;
      end++;
    } /* while */
    assert(prefixlen>0);
    subst=find_subst((char*)start,prefixlen);
    if (subst!=NULL) {
      /* properly match the pattern and substitute */
      if (!substpattern(start,buffersize-(int)(start-line),subst->first,subst->second))
        start=end;      /* match failed, skip this prefix */
      /* match succeeded: do not update "start", because the substitution text
       * may be matched by other macros
       */
    } else {
      start=end;        /* no macro with this prefix, skip this prefix */
    } /* if */
  } /* while */
}

#endif

/*  preprocess
 *
 *  Reads a line by readline() into "pline" and performs basic preprocessing:
 *  deleting comments, skipping lines with false "#if.." code and recognizing
 *  other compiler directives. There is an indirect recursion: lex() calls
 *  preprocess() if a new line must be read, preprocess() calls command(),
 *  which at his turn calls lex() to identify the token.
 *
 *  Global references: lptr     (altered)
 *                     pline    (altered)
 *                     freading (referred to only)
 */
SC_FUNC void preprocess(void)
{
  int iscommand;
  PC_PROFILE_COUNTER(lines);
  PC_PROFILE_BEGIN(preprocess);

  if (!freading) {
    PC_PROFILE_END(preprocess,0);
    return;
  }
  do {
    PC_PROFILE_INCREMENT(lines);
    readline(pline);
    stripcomment(pline);  /* ??? no need for this when reading back from list file (in the second pass) */
    lptr=pline;           /* set "line pointer" to start of the parsing buffer */
    iscommand=command();
    if (iscommand!=CMD_NONE)
      errorset(sRESET,0); /* reset error flag ("panic mode") on empty line or directive */
    #if !defined NO_DEFINE
      if (iscommand==CMD_NONE) {
        assert(lptr!=term_expr);
        substallpatterns(pline,sLINEMAX);
        lptr=pline;       /* reset "line pointer" to start of the parsing buffer */
      } /* if */
    #endif
    if (sc_status==statSECOND && freading
        && (iscommand==CMD_NONE || iscommand==CMD_EMPTYLINE || iscommand==CMD_DIRECTIVE))
    {
      listline++;
      if (fline!=listline) {
        listline=fline;
        setlinedirect(fline);
      } /* if */
      if (iscommand==CMD_EMPTYLINE)
        pc_writeasm(outf,"\n");
      else
        pc_writeasm(outf,(char*)pline);
    } /* if */
  } while (iscommand!=CMD_NONE && iscommand!=CMD_TERM && freading); /* enddo */
  PC_PROFILE_END(preprocess,lines);
}

static const unsigned char *unpackedstring(const unsigned char *lptr,int *flags)
{
  const unsigned char *stringize;
  int instring=1;
  if (*flags & STRINGIZE)                 /* ignore leading spaces after the # */
    while (*lptr==' ' || *lptr=='\t')     /* this is as defines with parameters may add them */
      lptr++;                             /* when you use a space after , in a match pattern */
  while (*lptr!='\0') {
    if (*lptr=='\a') {
      lptr++;
      continue;
    } /* if */
    if (!instring) {
      if (*lptr=='\"') {
        instring=1;
      } else if (*lptr=='#') {
        while (*++lptr==' ' || *lptr=='\t');
        lptr--;
        instring=1;
        *flags |= STRINGIZE;
      } else if (*lptr==')' || *lptr==',' || *lptr=='}' || *lptr==';' ||
                 *lptr==':' || *lptr=='\r' || *lptr=='\n') {
        break;
      } else if (*lptr!=' ' && *lptr!='\t') {
        error(1,"-string end-","-identifier-");
        break;
      }
      lptr++;
      continue;
    }
    if (*flags & STRINGIZE) {
      stringize=lptr; /* check we're still in a valid stringize string */
      while (*stringize==' ' || *stringize=='\t')
        stringize++; /* find next non space */
      if (*stringize=='#') { /* new stringize string */
        lptr=stringize+1;
        while (*lptr==' ' || *lptr=='\t')
          lptr++;
        continue;
      } else if (*stringize=='\"') { /* new string */
        lptr=stringize+1;
        *flags &= ~STRINGIZE;
        continue;
      } else if (*stringize==',' || *stringize==')' || *stringize=='}' ||
                 *stringize==';') { /* end */
        lptr=stringize;
        break;
      } else if (*stringize=='\0') {
        lptr=stringize;
        *flags &= ~STRINGIZE; /* shouldn't happen - trigger an error */
        break;
      }
    } else {
      if (*lptr=='\"') {
        stringize=lptr++;
        instring=0;
        continue;
      } /* if (*flags & STRINGIZE) */
    }
    litadd(litchar(&lptr,*flags | UTF8MODE));  /* litchar() alters "lptr" */
  } /* while */
  litadd(0);

  if (*lptr==',' || *lptr==')' || *lptr=='}' || *lptr==';' ||
      *lptr==':' || *lptr=='\n' || *lptr=='\r')
    lptr=stringize;           /* backtrack to end of last string for closing " */
  return lptr;
}

static const unsigned char *packedstring(const unsigned char *lptr,int *flags)
{
  int i;
  ucell val,c;
  const unsigned char *stringize;
  int instring=1;
  if (*flags & STRINGIZE)
    while (*lptr==' ' || *lptr=='\t')
      lptr++;

  i=sizeof(ucell)-(sCHARBITS/8); /* start at most significant byte */
  val=0;
  while (*lptr!='\0') {
    if (*lptr=='\a') {          /* ignore '\a' (which was inserted at a line concatenation) */
      lptr++;
      continue;
    } /* if */
    if (!instring) {
      if (*lptr=='\"') {
        instring=1;
      } else if (*lptr=='#') {
        while (*++lptr==' ' || *lptr=='\t');
        lptr--;
        instring=1;
        *flags |= STRINGIZE;
      } else if (*lptr==')' || *lptr==',' || *lptr=='}' || *lptr==';' ||
                 *lptr==':' || *lptr=='\r' || *lptr=='\n') {
        break;
      } else if (*lptr!=' ' && *lptr!='\t') {
        error(1,"-string end-","-identifier-");
        break;
      }
      lptr++;
      continue;
    }
    if (*flags & STRINGIZE) {
      stringize=lptr; /* check we're still in a valid stringize string */
      while (*stringize==' ' || *stringize=='\t')
        stringize++; /* find next non space */
      if (*stringize=='#') { /* new stringize string */
        lptr=stringize+1;
        while (*lptr==' ' || *lptr=='\t')
          lptr++;
        continue;
      } else if (*stringize=='\"') { /* new string */
        lptr=stringize+1;
        *flags &= ~STRINGIZE;
        continue;
      } else if (*stringize==',' || *stringize==')' || *stringize=='}' ||
                 *stringize==';') { /* end */
        lptr=stringize;
        break;
      } else if (*stringize=='\0') {
        lptr=stringize;
        *flags &= ~STRINGIZE; /* shouldn't happen - trigger an error */
        break;
      }
    } else {
      if (*lptr=='\"') {
        stringize=lptr++;
        instring=0;
        continue;
      } /* if (*flags & STRINGIZE) */
    }
    c=litchar(&lptr,*flags);     /* litchar() alters "lptr" */
    if (c>=(ucell)(1 << sCHARBITS))
      error(43);                /* character constant exceeds range */
    val |= (c << 8*i);
    if (i==0) {
      litadd(val);
      val=0;
    } /* if */
    i=(i+sizeof(ucell)-(sCHARBITS/8)) % sizeof(ucell);
  } /* while */
  /* save last code; make sure there is at least one terminating zero character */
  if (i!=(int)(sizeof(ucell)-(sCHARBITS/8)))
    litadd(val);        /* at least one zero character in "val" */
  else
    litadd(0);          /* add full cell of zeros */

  if (*lptr==',' || *lptr==')' || *lptr=='}' || *lptr==';' ||
      *lptr==':' || *lptr=='\n' || *lptr=='\r')
    lptr=stringize;     /* backtrack to end of last string for closing " */
  return lptr;
}

/*  lex(lexvalue,lexsym)        Lexical Analysis
 *
 *  lex() first deletes leading white space, then checks for multi-character
 *  operators, keywords (including most compiler directives), numbers,
 *  labels, symbols and literals (literal characters are converted to a number
 *  and are returned as such). If every check fails, the line must contain
 *  a single-character operator. So, lex() returns this character. In the other
 *  case (something did match), lex() returns the number of the token. All
 *  these tokens have been assigned numbers above 255.
 *
 *  Some tokens have "attributes":
 *     tNUMBER        the value of the number is return in "lexvalue".
 *     tRATIONAL      the value is in IEEE 754 encoding or in fixed point
 *                    encoding in "lexvalue".
 *     tSYMBOL        the first sNAMEMAX characters of the symbol are
 *                    stored in a buffer, a pointer to this buffer is
 *                    returned in "lexsym".
 *     tLABEL         the first sNAMEMAX characters of the label are
 *                    stored in a buffer, a pointer to this buffer is
 *                    returned in "lexsym".
 *     tSTRING        the string is stored in the literal pool, the index
 *                    in the literal pool to this string is stored in
 *                    "lexvalue".
 *
 *  lex() stores all information (the token found and possibly its attribute)
 *  in global variables. This allows a token to be examined twice. If "_pushed"
 *  is true, this information is returned.
 *
 *  Global references: lptr          (altered)
 *                     fline         (referred to only)
 *                     litidx        (referred to only)
 *                     _lextok, _lexval, _lexstr
 *                     _pushed
 */

static int _pushed;
static int _lextok;
static cell _lexval;
static char _lexstr[sLINEMAX+1];
static int _lexnewline;

SC_FUNC void lexinit(void)
{
  include_if_base=0;    /* no parent conditional directives */
  iflevel=0;            /* preprocessor: nesting of "#if" is currently 0 */
  skiplevel=0;          /* preprocessor: not currently skipping */
  icomment=0;           /* currently not in a multiline comment */
  listline=-1;          /* force a #line directive when writing a new listing */
  _pushed=FALSE;        /* no token pushed back into lex */
  _lexnewline=FALSE;
}

char *sc_tokens[] = {
         "*=", "/=", "%=", "+=", "-=", "<<=", ">>>=", ">>=", "&=", "^=", "|=",
         "||", "&&", "==", "!=", "<=", ">=", "<<", ">>>", ">>", "++", "--",
         "...", "..", "::",
         "assert", "*begin", "break", "case", "char", "const", "continue", "default",
         "defined", "do", "else", "emit", "__emit", "*end", "enum", "exit", "for",
         "forward", "goto", "if", "native", "new", "operator", "public", "return",
         "sizeof", "sleep", "state", "static", "stock", "switch", "tagof", "*then",
         "while", "__addressof",
         "#assert", "#define", "#else", "#elseif", "#emit", "#endif", "#endinput",
         "#endscript", "#error", "#file", "#if", "#include", "#line", "#pragma",
         "#tryinclude", "#undef", "#warning",
         ";", ";", "-integer value-", "-rational value-", "-identifier-",
         "-label-", "-string-",
         "-any value-", "-numeric value-", "-data offset-", "-local variable-",
         "-function-", "-native function-", "-nonnegative integer-"
       };

static unsigned char chartab[256];      /* bit 0: alpha, bit 1: digit */
static int chartab_ready;
static void chartab_init(void);
#define LEXTAB_MAX 40
static short lextab_ops[256][LEXTAB_MAX+1];
static short lextab_words[256][LEXTAB_MAX+1];
static int lextab_ready=0;

static void lextab_init(void)
{
  int c,i,nops[256],nwords[256];
  for (c=0; c<256; c++) {
    nops[c]=nwords[c]=0;
    lextab_ops[c][0]=lextab_words[c][0]=-1;
  } /* for */
  for (i=tFIRST; i<=tLAST; i++) {
    c=(unsigned char)*sc_tokens[i-tFIRST];
    if (i<=tMIDDLE) {
      assert(nops[c]<LEXTAB_MAX);
      lextab_ops[c][nops[c]++]=(short)(i-tFIRST);
      lextab_ops[c][nops[c]]=-1;
    } else {
      assert(nwords[c]<LEXTAB_MAX);
      lextab_words[c][nwords[c]++]=(short)(i-tFIRST);
      lextab_words[c][nwords[c]]=-1;
    } /* if */
  } /* for */
  if (!chartab_ready)
    chartab_init();
  lextab_ready=1;
}

static int lex_token(cell *lexvalue,char **lexsym)
{
  int i,toolong,newline,stringflags;
  char **tokptr;
  const unsigned char *starttoken;

  if (_pushed) {
    _pushed=FALSE;      /* reset "_pushed" flag */
    *lexvalue=_lexval;
    *lexsym=_lexstr;
    return _lextok;
  } /* if */

  _lextok=0;            /* preset all values */
  _lexval=0;
  _lexstr[0]='\0';
  *lexvalue=_lexval;
  *lexsym=_lexstr;
  _lexnewline=FALSE;
  if (!freading)
    return 0;

  newline= (lptr==pline);       /* does lptr point to start of line buffer */
  while (*lptr<=' ') {          /* delete leading white space */
    if (*lptr=='\0') {
      preprocess();             /* preprocess resets "lptr" */
      if (!freading)
        return 0;
      if (lptr==term_expr)      /* special sequence to terminate a pending expression */
        return (_lextok=tENDEXPR);
      _lexnewline=TRUE;         /* set this after preprocess(), because
                                 * preprocess() calls lex() recursively */
      newline=TRUE;
    } else {
      lptr+=1;
    } /* if */
  } /* while */
  if (newline) {
    stmtindent=0;
    for (i=0; i<(int)(lptr-pline); i++)
      if (pline[i]=='\t' && sc_tabsize>0)
        stmtindent += (int)(sc_tabsize - (stmtindent+sc_tabsize) % sc_tabsize);
      else
        stmtindent++;
  } /* if */

  /* Only tokens that start with the same character as the input can match, so
   * the candidates are looked up by first character (in table order). */
  if (!lextab_ready)
    lextab_init();
  {
    const short *cand=lextab_ops[(unsigned char)*lptr];
    for (; *cand>=0; cand++) {  /* match multi-character operators */
      i=tFIRST+*cand;
      tokptr=sc_tokens+*cand;
      if (match(*tokptr,FALSE)) {
        _lextok=i;
        if (pc_docexpr)   /* optionally concatenate to documentation string */
          insert_autolist(*tokptr);
        return _lextok;
      } /* if */
    } /* for */
    cand=lextab_words[(unsigned char)*lptr];
    for (; *cand>=0; cand++) {  /* match reserved words and compiler directives */
      i=tFIRST+*cand;
      tokptr=sc_tokens+*cand;
      if (match(*tokptr,TRUE)) {
        _lextok=i;
        errorset(sRESET,0); /* reset error flag (clear the "panic mode")*/
        if (pc_docexpr)   /* optionally concatenate to documentation string */
          insert_autolist(*tokptr);
        return _lextok;
      } /* if */
    } /* for */
  }

  starttoken=lptr;      /* save start pointer (for concatenating to documentation string) */
  /* all numeric formats start with a digit: skip the parsers for other tokens */
  if ((chartab[(unsigned char)*lptr] & 2)!=0 && (i=number(&_lexval,lptr))!=0) {   /* number */
    _lextok=tNUMBER;
    *lexvalue=_lexval;
    lptr+=i;
  } else if ((chartab[(unsigned char)*lptr] & 2)!=0 && (i=ftoi(&_lexval,lptr))!=0) {
    _lextok=tRATIONAL;
    *lexvalue=_lexval;
    lptr+=i;
  } else if (alpha(*lptr)) {            /* symbol or label */
    /*  Note: only sNAMEMAX characters are significant. The compiler
     *        generates a warning if a symbol exceeds this length.
     */
    _lextok=tSYMBOL;
    i=0;
    toolong=0;
    while (alphanum(*lptr)){
      _lexstr[i]=*lptr;
      lptr+=1;
      if (i<sNAMEMAX)
        i+=1;
      else
        toolong=1;
    } /* while */
    _lexstr[i]='\0';
    if (toolong)
      error(200,_lexstr,sNAMEMAX);  /* symbol too long, truncated to sNAMEMAX chars */
    if (_lexstr[0]==PUBLIC_CHAR && _lexstr[1]=='\0') {
      _lextok=PUBLIC_CHAR;  /* '@' all alone is not a symbol, it is an operator */
    } else if (_lexstr[0]=='_' && _lexstr[1]=='\0') {
      _lextok='_';      /* '_' by itself is not a symbol, it is a placeholder */
    } /* if */
    if (*lptr==':' && *(lptr+1)!=':' && _lextok!=PUBLIC_CHAR) {
      if (sc_allowtags) {
        _lextok=tLABEL; /* it wasn't a normal symbol, it was a label/tagname */
        lptr+=1;        /* skip colon */
      } else if (find_constval(&tagname_tab,_lexstr,0)!=NULL) {
        /* this looks like a tag override (because a tag with this name
         * exists), but tags are not allowed right now, so it is probably an
         * error
         */
        error(220);
      } /* if */
    } /* if */
    } else if (*lptr=='\"' || *lptr=='#' || (*lptr==sc_ctrlchar && (*(lptr+1)=='\"' || *(lptr+1)=='#')))
  {                                     /* unpacked string literal */
    _lextok=tSTRING;
    stringflags=(*lptr==sc_ctrlchar) ? RAWMODE : 0;
    stringflags|=(*lptr=='#' || (*lptr==sc_ctrlchar && *(lptr+1)=='#')) ? STRINGIZE : 0;
    *lexvalue=_lexval=litidx;
    lptr+=1;            /* skip double quote */
    if ((stringflags & RAWMODE)!=0)
      lptr+=1;          /* skip "escape" character too */
    lptr=sc_packstr ? packedstring(lptr,&stringflags) : unpackedstring(lptr,&stringflags);
    if (*lptr=='\"')
      lptr+=1;          /* skip final quote */
    else if (!(stringflags & STRINGIZE))
      error(37);        /* invalid (non-terminated) string */
  } else if ((*lptr=='!' && (*(lptr+1)=='\"' || *(lptr+1)=='#'))
             || (*lptr=='!' && *(lptr+1)==sc_ctrlchar && (*(lptr+2)=='\"'  || *(lptr+2)=='#'))
             || (*lptr==sc_ctrlchar && *(lptr+1)=='!' && (*(lptr+2)=='\"'  || *(lptr+2)=='#')))
  {                                     /* packed string literal */
    _lextok=tSTRING;
    stringflags=0;
    if (*lptr==sc_ctrlchar || *(lptr+1)==sc_ctrlchar) {
      stringflags=RAWMODE;
      if (*(lptr+2)=='#')
        stringflags |= STRINGIZE;
    } else if (*(lptr+1)=='#') {
      stringflags = STRINGIZE;
    }
    *lexvalue=_lexval=litidx;
    lptr+=2;            /* skip exclamation point and double quote */
    if ((stringflags & RAWMODE)!=0)
      lptr+=1;          /* skip "escape" character too */
    lptr=sc_packstr ? unpackedstring(lptr,&stringflags) : packedstring(lptr,&stringflags);
    if (*lptr=='\"')
      lptr+=1;          /* skip final quote */
    else if (!(stringflags & STRINGIZE))
      error(37);        /* invalid (non-terminated) string */
  } else if (*lptr=='\'') {             /* character literal */
    lptr+=1;            /* skip quote */
    _lextok=tNUMBER;
    *lexvalue=_lexval=litchar(&lptr,UTF8MODE);
    if (*lptr=='\'')
      lptr+=1;          /* skip final quote */
    else
      error(27);        /* invalid character constant (must be one character) */
  } else if (*lptr==';') {      /* semicolumn resets "error" flag */
    _lextok=';';
    lptr+=1;
    errorset(sRESET,0); /* reset error flag (clear the "panic mode")*/
  } else {
    _lextok=*lptr;      /* if every match fails, return the character */
    lptr+=1;            /* increase the "lptr" pointer */
  } /* if */

  if (pc_docexpr) {     /* optionally concatenate to documentation string */
    char *docstr=(char*)malloc(((int)(lptr-starttoken)+1)*sizeof(char));
    if (docstr!=NULL) {
      strlcpy(docstr,(char*)starttoken,(int)(lptr-starttoken)+1);
      insert_autolist(docstr);
      free(docstr);
    } /* if */
  } /* if */
  return _lextok;
}

SC_FUNC int lex(cell *lexvalue,char **lexsym)
{
  int token;
  PC_PROFILE_BEGIN(lex);
  token=lex_token(lexvalue,lexsym);
  PC_PROFILE_END(lex,1);
  return token;
}

/*  lexpush
 *
 *  Pushes a token back, so the next call to lex() will return the token
 *  last examined, instead of a new token.
 *
 *  Only one token can be pushed back.
 *
 *  In fact, lex() already stores the information it finds into global
 *  variables, so all that is to be done is set a flag that informs lex()
 *  to read and return the information from these variables, rather than
 *  to read in a new token from the input file.
 */
SC_FUNC void lexpush(void)
{
  assert(_pushed==FALSE);
  _pushed=TRUE;
}

/*  lexclr
 *
 *  Sets the variable "_pushed" to 0 to make sure lex() will read in a new
 *  symbol (a not continue with some old one). This is required upon return
 *  from Assembler mode, and in a few cases after detecting an syntax error.
 */
SC_FUNC void lexclr(int clreol)
{
  _pushed=FALSE;
  if (clreol) {
    lptr=(unsigned char*)strchr((char*)pline,'\0');
    assert(lptr!=NULL);
  } /* if */
}

/*  matchtoken
 *
 *  This routine is useful if only a simple check is needed. If the token
 *  differs from the one expected, it is pushed back.
 *  This function returns 1 for "token found" and 2 for "implied statement
 *  termination token" found --the statement termination is an end of line in
 *  an expression where there is no pending operation. Such an implied token
 *  (i.e. not present in the source code) should not be pushed back, which is
 *  why it is sometimes important to distinguish the two.
 */
SC_FUNC int matchtoken(int token)
{
  cell val;
  char *str;
  int tok;

  tok=lex(&val,&str);
  if (tok==token || (token==tTERM && (tok==';' || tok==tENDEXPR))) {
    return 1;
  } else if (!sc_needsemicolon && token==tTERM && (_lexnewline || !freading)) {
    /* Push "tok" back, because it is the token following the implicit statement
     * termination (newline) token.
     */
    lexpush();
    return 2;
  } else {
    lexpush();
    return 0;
  } /* if */
}

/*  tokeninfo
 *
 *  Returns additional information of a token after using "matchtoken()"
 *  or needtoken(). It does no harm using this routine after a call to
 *  "lex()", but lex() already returns the same information.
 *
 *  The token itself is the return value. Normally, this one is already known.
 */
SC_FUNC int tokeninfo(cell *val,char **str)
{
  /* if the token was pushed back, tokeninfo() returns the token and
   * parameters of the *next* token, not of the *current* token.
   */
  assert(!_pushed);
  *val=_lexval;
  *str=_lexstr;
  return _lextok;
}

/*  needtoken
 *
 *  This routine checks for a required token and gives an error message if
 *  it isn't there (and returns 0/FALSE in that case). Like function matchtoken(),
 *  this function returns 1 for "token found" and 2 for "statement termination
 *  token" found; see function matchtoken() for details.
 *
 *  Global references: _lextok;
 */
SC_FUNC int needtoken(int token)
{
  char s1[20],s2[20];
  int t;

  if ((t=matchtoken(token))!=0) {
    return t;
  } else {
    /* token already pushed back */
    assert(_pushed);
    if (token<256)
      sprintf(s1,"%c",(char)token);        /* single character token */
    else
      strcpy(s1,sc_tokens[token-tFIRST]);  /* multi-character symbol */
    if (!freading)
      strcpy(s2,"-end of file-");
    else if (_lextok<256)
      sprintf(s2,"%c",(char)_lextok);
    else
      strcpy(s2,sc_tokens[_lextok-tFIRST]);
    error(1,s1,s2);     /* expected ..., but found ... */
    return FALSE;
  } /* if */
}

/*  match
 *
 *  Compares a series of characters from the input file with the characters
 *  in "st" (that contains a token). If the token on the input file matches
 *  "st", the input file pointer "lptr" is adjusted to point to the next
 *  token, otherwise "lptr" remains unaltered.
 *
 *  If the parameter "end: is true, match() requires that the first character
 *  behind the recognized token is non-alphanumeric.
 *
 *  Global references: lptr   (altered)
 */
static int match(char *st,int end)
{
  int k;
  const unsigned char *ptr;

  k=0;
  ptr=lptr;
  while (st[k]) {
    if ((unsigned char)st[k]!=*ptr)
      return 0;
    k+=1;
    ptr+=1;
  } /* while */
  if (end) {            /* symbol must terminate with non-alphanumeric char */
    if (alphanum(*ptr))
      return 0;
  } /* if */
  lptr=ptr;     /* match found, skip symbol */
  return 1;
}

static void chk_grow_litq(void)
{
  if (litidx>=litmax) {
    cell *p;

    litmax+=sDEF_LITMAX;
    p=(cell *)realloc(litq,litmax*sizeof(cell));
    if (p==NULL)
      error(102,"literal table");   /* literal table overflow (fatal error) */
    litq=p;
  } /* if */
}

/*  litadd
 *
 *  Adds a value at the end of the literal queue. The literal queue is used
 *  for literal strings used in functions and for initializing array variables.
 *
 *  Global references: litidx  (altered)
 *                     litq    (altered)
 */
SC_FUNC void litadd(cell value)
{
  chk_grow_litq();
  assert(litidx<litmax);
  litq[litidx++]=value;
}

/*  litinsert
 *
 *  Inserts a value into the literal queue. This is sometimes necessary for
 *  initializing multi-dimensional arrays.
 *
 *  Global references: litidx  (altered)
 *                     litq    (altered)
 */
SC_FUNC void litinsert(cell value,int pos)
{
  chk_grow_litq();
  assert(litidx<litmax);
  assert(pos>=0 && pos<=litidx);
  memmove(litq+(pos+1),litq+pos,(litidx-pos)*sizeof(cell));
  litidx++;
  litq[pos]=value;
}

/*  litchar
 *
 *  Return current literal character and increase the pointer to point
 *  just behind this literal character.
 *
 *  Note: standard "escape sequences" are suported, but the backslash may be
 *        replaced by another character; the syntax '\ddd' is supported,
 *        but ddd must be decimal!
 */
static cell litchar(const unsigned char **lptr,int flags)
{
  cell c=0;
  const unsigned char *cptr;

  cptr=*lptr;
  if ((flags & RAWMODE)!=0 || *cptr!=sc_ctrlchar) {  /* no escape character */
    #if !defined NO_UTF8
      if (sc_is_utf8 && (flags & UTF8MODE)!=0) {
        c=get_utf8_char(cptr,&cptr);
        assert(c>=0);   /* file was already scanned for conformance to UTF-8 */
      } else {
    #endif
      #if !defined NO_CODEPAGE
        c=cp_translate(cptr,&cptr);
      #else
        c=*cptr;
        cptr+=1;
      #endif
    #if !defined NO_UTF8
      } /* if */
    #endif
  } else {
    cptr+=1;
    if (*cptr==sc_ctrlchar) {
      c=*cptr;          /* \\ == \ (the escape character itself) */
      cptr+=1;
    } else {
      switch (*cptr) {
      case 'a':         /* \a == audible alarm */
        c=7;
        cptr+=1;
        break;
      case 'b':         /* \b == backspace */
        c=8;
        cptr+=1;
        break;
      case 'e':         /* \e == escape */
        c=27;
        cptr+=1;
        break;
      case 'f':         /* \f == form feed */
        c=12;
        cptr+=1;
        break;
      case 'n':         /* \n == NewLine character */
        c=10;
        cptr+=1;
        break;
      case 'r':         /* \r == carriage return */
        c=13;
        cptr+=1;
        break;
      case 't':         /* \t == horizontal TAB */
        c=9;
        cptr+=1;
        break;
      case 'v':         /* \v == vertical TAB */
        c=11;
        cptr+=1;
        break;
      case 'x':
        cptr+=1;
        c=0;
        while (ishex(*cptr)) {
          if (isdigit(*cptr))
            c=(c<<4)+(*cptr-'0');
          else
            c=(c<<4)+(tolower(*cptr)-'a'+10);
          cptr++;
        } /* while */
        if (*cptr==';')
          cptr++;       /* swallow a trailing ';' */
        break;
      case '\'':        /* \' == ' (single quote) */
      case '"':         /* \" == " (single quote) */
      case '%':         /* \% == % (percent) */
        c=*cptr;
        cptr+=1;
        break;
      case '#':
      case ',':
      case ';':
      case ')':
      case '}':
        if (flags & STRINGIZE) {
          c=*cptr;
          cptr+=1;
        } else {
          error(27);    /* invalid character constant - only valid in stringize */
        }
        break;
      default:
        if (isdigit(*cptr)) {   /* \ddd */
          c=0;
          while (*cptr>='0' && *cptr<='9')  /* decimal! */
            c=c*10 + *cptr++ - '0';
          if (*cptr==';')
            cptr++;     /* swallow a trailing ';' */
        } else {
          error(27);    /* invalid character constant */
        } /* if */
      } /* switch */
    } /* if */
  } /* if */
  *lptr=cptr;
  assert(c>=0);
  return c;
}

/*  alpha
 *
 *  Test if character "c" is alphabetic ("a".."z"), an underscore ("_")
 *  or an "at" sign ("@"). The "@" is an extension to standard C.
 */

static void chartab_init(void)
{
  int i;
  for (i=0; i<256; i++)
    chartab[i]=(unsigned char)((isalpha(i) || i=='_' || i==PUBLIC_CHAR ? 1 : 0) | (isdigit(i) ? 2 : 0));
  chartab_ready=1;
}

static int alpha(char c)
{
  if (!chartab_ready)
    chartab_init();
  return chartab[(unsigned char)c] & 1;
}

/*  alphanum
 *
 *  Test if character "c" is alphanumeric ("a".."z", "0".."9", "_" or "@")
 */
SC_FUNC int alphanum(char c)
{
  if (!chartab_ready)
    chartab_init();
  return chartab[(unsigned char)c] & 3;
}

/*  ishex
 *
 *  Test if character "c" is a hexadecimal digit ("0".."9" or "a".."f").
 */
SC_FUNC int ishex(char c)
{
  return (c>='0' && c<='9') || (c>='a' && c<='f') || (c>='A' && c<='F');
}

static uint32_t murmurhash2_aligned(const void *key,int len,uint32_t seed)
{
  /* Based on public domain code by Austin Appleby.
   * https://github.com/aappleby/smhasher/blob/master/src/MurmurHash2.cpp
   */
  #define MIX(h,k,m) { k *= m; k ^= k >> r; k *= m; h *= m; h ^= k; }

  const uint32_t m=0x5bd1e995;
  const int r=24;
  const unsigned char *data=(const unsigned char *)key;
  uint32_t h=seed ^ len;
  int align=(int)(size_t)data & 3;
  int sl,sr;

  if (align && (len>=4)) {
    // Pre-load the temp registers
    uint32_t t=0,d=0;

    switch (align) {
      case 1: t |= data[2] << 16;
      case 2: t |= data[1] << 8;
      case 3: t |= data[0];
    } /* switch */

    t <<= (8*align);

    data += 4-align;
    len -= 4-align;

    sl=8*(4-align);
    sr=8*align;

    // Mix
    while (len>=4) {
      uint32_t k;

      d=*(uint32_t *)data;
      t=(t >> sr) | (d << sl);

      k=t;

      MIX(h,k,m);

      t=d;

      data += 4;
      len -= 4;
    } /* while */

    // Handle leftover data in temp registers
    d=0;
    if (len>=align) {
      uint32_t k;

      switch (align) {
      case 3: d |= data[2] << 16;
      case 2: d |= data[1] << 8;
      case 1: d |= data[0];
      } /* switch */

      k=(t >> sr) | (d << sl);
      MIX(h,k,m);

      data += align;
      len -= align;

      //----------
      // Handle tail bytes
      switch (len) {
      case 3: h ^= data[2] << 16;
      case 2: h ^= data[1] << 8;
      case 1: h ^= data[0];
          h *= m;
      } /* switch */
    } else {
      switch (len) {
      case 3: d |= data[2] << 16;
      case 2: d |= data[1] << 8;
      case 1: d |= data[0];
      case 0: h ^= (t >> sr) | (d << sl);
          h *= m;
      } /* switch */
    } /* if */

    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;

    return h;
  } else {
    while (len>=4) {
      uint32_t k=*(uint32_t *)data;

      MIX(h,k,m);

      data += 4;
      len -= 4;
    } /* while */

    //----------
    // Handle tail bytes
    switch (len) {
    case 3: h ^= data[2] << 16;
    case 2: h ^= data[1] << 8;
    case 1: h ^= data[0];
        h *= m;
    } /* switch */

    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;

    return h;
  } /* if */

  #undef MIX
}

#define namehash(name) \
        (HASHTABLE_U64)murmurhash2_aligned(name,strlen(name),0)

static void symbol_cache_add(symbol *sym)
{
  const HASHTABLE_U64 key=namehash(sym->name);
  symbol **pcache_sym=(symbol **)hashtable_find(&symbol_cache_ht,key);
  symbol *cache_sym;

  if (pcache_sym==NULL) {
    if (hashtable_insert(&symbol_cache_ht,key,&sym)==0)
      error(103);       /* insufficient memory */
    return;
  } /* if */
  cache_sym=*pcache_sym;
  while (cache_sym->htnext!=NULL)
    cache_sym=cache_sym->htnext;
  cache_sym->htnext=sym;
}

static void symbol_cache_remove(symbol *sym)
{
  const HASHTABLE_U64 key=namehash(sym->name);
  symbol **pcache_sym;
  symbol *cache_sym=NULL;
  symbol *parent_cache_sym=NULL;

  pcache_sym=(symbol **)hashtable_find(&symbol_cache_ht,key);
  if (pcache_sym!=NULL)
    cache_sym=*pcache_sym;
  for ( ;; ) {
    if (cache_sym==NULL)
      return;
    if (cache_sym==sym)
      break;
    parent_cache_sym=cache_sym;
    cache_sym=cache_sym->htnext;
  } /* for */

  if (parent_cache_sym==NULL) {
    if (cache_sym->htnext==NULL)
      hashtable_remove(&symbol_cache_ht,key);
    else
      *pcache_sym=cache_sym->htnext;
  } else {
    parent_cache_sym->htnext=cache_sym->htnext;
  } /* if */
}

/* Lookup uses the global hash immediately. Queue new symbols in reverse
 * insertion order and materialize list order only for sweeps and mutations. */
static symbol *pending_globals;

static symbol *merge_global_symbols(symbol *newer,symbol *older)
{
  symbol *first;
  symbol **tail=&first;

  while (newer!=NULL && older!=NULL) {
    /* Equal names are inserted before older entries. Keep the old list's
     * existing order even when an operator has been renamed in place. */
    if (strcmp(newer->name,older->name)<=0) {
      *tail=newer;
      tail=&newer->next;
      newer=newer->next;
    } else {
      *tail=older;
      tail=&older->next;
      older=older->next;
    }
  }
  *tail=(newer!=NULL) ? newer : older;
  return first;
}

static symbol *sort_pending_globals(symbol *first)
{
  symbol *middle=first,*fast=first->next,*second;

  if (fast==NULL)
    return first;
  while (fast!=NULL && fast->next!=NULL) {
    middle=middle->next;
    fast=fast->next->next;
  }
  second=middle->next;
  middle->next=NULL;
  return merge_global_symbols(sort_pending_globals(first),sort_pending_globals(second));
}

SC_FUNC symbol *global_symbol_table(void)
{
  if (pending_globals!=NULL) {
    glbtab.next=merge_global_symbols(sort_pending_globals(pending_globals),glbtab.next);
    pending_globals=NULL;
  }
  return &glbtab;
}

static symbol *add_symbol(symbol *entry)
{
  symbol *newsym;
  symbol **head=(entry->vclass==sGLOBAL) ? &pending_globals : &loctab.next;
  PC_PROFILE_BEGIN(symbols);

  if ((newsym=(symbol *)malloc(sizeof(symbol)))==NULL) {
    error(103);
    return NULL;
  } /* if */
  memcpy(newsym,entry,sizeof(symbol));
  /* Locals remain in reverse declaration order for nested scope lookup. */
  newsym->next=*head;
  *head=newsym;
  newsym->htnext=NULL;
  if (newsym->vclass==sGLOBAL)
    symbol_cache_add(newsym);
  PC_PROFILE_END(symbols,1);
  return newsym;
}

static void free_symbol(symbol *sym)
{
  arginfo *arg;

  /* free all sub-symbol allocated memory blocks, depending on the
   * kind of the symbol
   */
  assert(sym!=NULL);
  if (sym->ident==iFUNCTN) {
    /* run through the argument list; "default array" arguments
     * must be freed explicitly; the tag list must also be freed */
    assert(sym->dim.arglist!=NULL);
    for (arg=sym->dim.arglist; arg->ident!=0; arg++) {
      if (arg->ident==iREFARRAY && arg->hasdefault)
        free(arg->defvalue.array.data);
      else if (arg->ident==iVARIABLE
               && ((arg->hasdefault & uSIZEOF)!=0 || (arg->hasdefault & uTAGOF)!=0))
        free(arg->defvalue.size.symname);
      assert(arg->tags!=NULL);
      free(arg->tags);
    } /* for */
    free(sym->dim.arglist);
    if (sym->states!=NULL) {
      delete_consttable(sym->states);
      free(sym->states);
    } /* if */
  } else if (sym->ident==iVARIABLE || sym->ident==iARRAY) {
    if (sym->states!=NULL) {
      delete_consttable(sym->states);
      free(sym->states);
    } /* if */
  } else if (sym->ident==iCONSTEXPR && (sym->usage & uENUMROOT)==uENUMROOT) {
    /* free the constant list of an enum root */
    assert(sym->dim.enumlist!=NULL);
    delete_consttable(sym->dim.enumlist);
    free(sym->dim.enumlist);
  } /* if */
  assert(sym->refer!=NULL);
  free(sym->refer);
  free(sym->refer_hash);
  if (sym->documentation!=NULL)
    free(sym->documentation);
  if (sym->vclass==sGLOBAL)
    symbol_cache_remove(sym);
  free(sym);
}

SC_FUNC void delete_symbol(symbol *root,symbol *sym)
{
  /* find the symbol and its predecessor
   * (this function assumes that you will never delete a symbol that is not
   * in the table pointed at by "root")
   */
  if (root==&glbtab)
    global_symbol_table();
  assert(root!=sym);
  while (root->next!=sym) {
    root=root->next;
    assert(root!=NULL);
  } /* while */

  /* unlink it, then free it */
  root->next=sym->next;
  free_symbol(sym);
}

SC_FUNC void delete_symbols(symbol *root,int level,int delete_labels,int delete_functions)
{
  symbol *sym,*parent_sym;
  constvalue *stateptr;
  int mustdelete;

  if (root==&glbtab)
    global_symbol_table();

  /* erase only the symbols with a deeper nesting level than the
   * specified nesting level */
  while (root->next!=NULL) {
    sym=root->next;
    if (sym->compound<level)
      break;
    switch (sym->ident) {
    case iLABEL:
      mustdelete=delete_labels;
      break;
    case iVARIABLE:
    case iARRAY:
      /* do not delete global variables if functions are preserved */
      mustdelete=delete_functions;
      break;
    case iREFERENCE:
      /* always delete references (only exist as function parameters) */
      mustdelete=TRUE;
      break;
    case iREFARRAY:
      /* a global iREFARRAY symbol is the return value of a function: delete
       * this only if "globals" must be deleted; other iREFARRAY instances
       * (locals) are also deleted
       */
      mustdelete=delete_functions;
      for (parent_sym=sym->parent; parent_sym!=NULL && parent_sym->ident!=iFUNCTN; parent_sym=parent_sym->parent)
        assert(parent_sym->ident==iREFARRAY);
      assert(parent_sym==NULL || (parent_sym->ident==iFUNCTN && parent_sym->parent==NULL));
      if (parent_sym==NULL || parent_sym->ident!=iFUNCTN)
        mustdelete=TRUE;
      break;
    case iCONSTEXPR:
      /* delete constants, except predefined constants */
      mustdelete=delete_functions || (sym->usage & uPREDEF)==0;
      break;
    case iFUNCTN:
      /* optionally preserve globals (variables & functions), but
       * NOT native functions
       */
      mustdelete=delete_functions || (sym->usage & uNATIVE)!=0;
      assert(sym->parent==NULL);
      break;
    case iARRAYCELL:
    case iARRAYCHAR:
    case iEXPRESSION:
    case iVARARGS:
    default:
      assert(0);
      break;
    } /* switch */
    if (mustdelete && (sym->flags & flagPREDEF)==0) {
      root->next=sym->next;
      free_symbol(sym);
    } else {
      /* if the function was prototyped, but not implemented in this source,
       * mark it as such, so that its use can be flagged
       */
      if (sym->ident==iFUNCTN && (sym->usage & uDEFINE)==0)
        sym->usage |= uMISSING;
      if ((sym->ident==iFUNCTN || sym->ident==iVARIABLE || sym->ident==iARRAY)
          && (sym->flags & flagPREDEF)==0)
        sym->usage &= ~uDEFINE; /* clear "defined" flag */
      /* set all states as "undefined" too */
      if (sym->states!=NULL)
        for (stateptr=sym->states->first; stateptr!=NULL; stateptr=stateptr->next)
          stateptr->value=0;
      /* for user defined operators, also remove the "prototyped" flag, as
       * user-defined operators *must* be declared before use
       */
      if (sym->ident==iFUNCTN && !alpha(*sym->name))
        sym->usage &= ~uPROTOTYPED;
      root=sym;                 /* skip the symbol */
    } /* if */
  } /* while */
}

SC_FUNC void rename_symbol(symbol *sym,const char *newname)
{
  const int isglobal=(sym->vclass==sGLOBAL);

  if (isglobal) {
    global_symbol_table();
    symbol_cache_remove(sym);
    sym->htnext=NULL;
  }
  strcpy(sym->name,newname);
  if (isglobal)
    symbol_cache_add(sym);
}

static symbol *find_matching_symbol(const symbol *root,const char *name,int fnumber,int automaton,int *cmptag)
{
  symbol *firstmatch=NULL;
  symbol *sym=root->next;
  int count=0;
  const int is_global=(root==&glbtab);

  if (is_global) {
    symbol **pcache_sym=(symbol **)hashtable_find(&symbol_cache_ht,namehash(name));
    sym=(pcache_sym!=NULL) ? *pcache_sym : NULL;
  } /* if */

  while (sym!=NULL) {
    if (strcmp(name,sym->name)==0                         /* check full name, including hash collisions */
        && (sym->parent==NULL || sym->ident==iCONSTEXPR)    /* sub-types (hierarchical types) are skipped, except for enum fields */
        && (sym->fnumber<0 || sym->fnumber==fnumber))       /* check file number for scope */
    {
      assert(sym->states==NULL || sym->states->first!=NULL); /* first element of the state list is the "root" */
      if (sym->ident==iFUNCTN
          || (automaton<0 && sym->states==NULL)
          || (automaton>=0 && sym->states!=NULL && state_getfsa(sym->states->first->index)==automaton))
      {
        if (cmptag==NULL && sym->fnumber==fnumber)
          return sym;     /* return first match */
        /* return closest match or first match; count number of matches */
        if (firstmatch==NULL)
          firstmatch=sym;
        if (cmptag!=NULL && *cmptag==0)
          count++;
        if (cmptag!=NULL && *cmptag==sym->tag) {
          firstmatch=sym; /* good match found */
          if (sym->fnumber==fnumber)
            break;
        } /* if */
      } /* if */
    } /* if */
    sym=(is_global) ? sym->htnext : sym->next;
  } /* while */
  if (cmptag!=NULL && firstmatch!=NULL) {
    if (*cmptag==0)
      *cmptag=count;
    else
      *cmptag=1;          /* set number of matches to 1 */
  } /* if */
  return firstmatch;
}

static symbol *find_symbol(const symbol *root,const char *name,int fnumber,int automaton,int *cmptag)
{
  symbol *result;
  PC_PROFILE_BEGIN(symbols);
  result=find_matching_symbol(root,name,fnumber,automaton,cmptag);
  PC_PROFILE_END(symbols,1);
  return result;
}

static symbol *find_symbol_child(const symbol *root,const symbol *sym)
{
  if (sym->child && sym->child->parent==sym)
    return sym->child;
  return NULL;
}

/* Adds "bywhom" to the list of referrers of "entry". Typically,
 * bywhom will be the function that uses a variable or that calls
 * the function.
 */
static unsigned referrer_hash(const symbol *sym)
{
  uintptr_t key=(uintptr_t)sym;
  key>>=4;
  key^=key>>11;
  return (unsigned)key;
}

static void insert_referrer_hash(symbol **table,int capacity,symbol *bywhom)
{
  unsigned slot=referrer_hash(bywhom) & (capacity-1);
  while (table[slot]!=NULL)
    slot=(slot+1) & (capacity-1);
  table[slot]=bywhom;
}

static int grow_referrer_hash(symbol *entry,int capacity)
{
  symbol **table=(symbol **)calloc(capacity,sizeof(*table));
  int i,count=0;
  if (table==NULL)
    return FALSE;
  for (i=0; i<entry->numrefers; i++)
    if (entry->refer[i]!=NULL) {
      insert_referrer_hash(table,capacity,entry->refer[i]);
      count++;
    }
  free(entry->refer_hash);
  entry->refer_hash=table;
  entry->refer_hash_capacity=capacity;
  entry->refer_hash_count=count;
  return TRUE;
}

SC_FUNC int refer_symbol(symbol *entry,symbol *bywhom)
{
  int count;

  assert(bywhom!=NULL);         /* it makes no sense to add a "void" referrer */
  assert(entry!=NULL);
  assert(entry->refer!=NULL);

  if (entry->refer_hash==NULL && entry->numrefers>=32 && entry->refer_capacity<=INT_MAX/2)
    grow_referrer_hash(entry,entry->refer_capacity*2);
  if (entry->refer_hash!=NULL) {
    unsigned slot=referrer_hash(bywhom) & (entry->refer_hash_capacity-1);
    while (entry->refer_hash[slot]!=NULL) {
      if (entry->refer_hash[slot]==bywhom)
        return TRUE;
      slot=(slot+1) & (entry->refer_hash_capacity-1);
    }
  } else {
    for (count=0; count<entry->numrefers && entry->refer[count]!=bywhom; count++)
      /* nothing */;
    if (count<entry->numrefers)
      return TRUE;
  }

  count=entry->first_free_referrer;
  if (count==entry->refer_capacity) {
    symbol **refer;
    int newsize;

    if (entry->refer_capacity>INT_MAX/2)
      return FALSE;
    newsize=2*entry->refer_capacity;
    if ((size_t)newsize>(size_t)-1/sizeof(*refer))
      return FALSE;
    refer=(symbol**)realloc(entry->refer,newsize*sizeof(*refer));
    if (refer==NULL)
      return FALSE;
    entry->refer=refer;
    entry->refer_capacity=newsize;
  }

  assert(count<=entry->numrefers);
  if (count==entry->numrefers)
    entry->numrefers++;
  entry->refer[count++]=bywhom;
  while (count<entry->numrefers && entry->refer[count]!=NULL)
    count++;
  entry->first_free_referrer=count;

  if (entry->refer_hash!=NULL) {
    int capacity=entry->refer_hash_capacity;
    if (entry->refer_hash_count+1>=capacity/2) {
      /* Rebuilding also inserts the referrer just written above. */
      if (capacity>INT_MAX/2 || !grow_referrer_hash(entry,capacity*2)) {
        free(entry->refer_hash);
        entry->refer_hash=NULL;
        entry->refer_hash_capacity=entry->refer_hash_count=0;
      }
    } else {
      insert_referrer_hash(entry->refer_hash,capacity,bywhom);
      entry->refer_hash_count++;
    }
  }
  return TRUE;
}

SC_FUNC void markusage(symbol *sym,int usage)
{
  assert(sym!=NULL);
  sym->usage |= (char)usage;
  if ((usage & uWRITTEN)!=0)
    sym->lnumber=fline;
  /* check if (global) reference must be added to the symbol */
  if ((usage & (uREAD | uWRITTEN))!=0) {
    /* only do this for global symbols */
    if (sym->vclass==sGLOBAL) {
      /* "curfunc" should always be valid, since statements may not occurs
       * outside functions; in the case of syntax errors, however, the
       * compiler may arrive through this function
       */
      if (curfunc!=NULL)
        refer_symbol(sym,curfunc);
    } /* if */
  } /* if */
}


/*  findglb
 *
 *  Returns a pointer to the global symbol (if found) or NULL (if not found)
 */
SC_FUNC symbol *findglb(const char *name,int filter)
{
  /* find a symbol with a matching automaton first */
  symbol *sym=NULL;

  if (filter>sGLOBAL && sc_curstates>0) {
    /* find a symbol whose state list matches the current fsa */
    sym=find_symbol(&glbtab,name,fcurrent,state_getfsa(sc_curstates),NULL);
    if (sym!=NULL && sym->ident!=iFUNCTN) {
      /* if sym!=NULL, we found a variable in the automaton; now we should
       * also verify whether there is an intersection between the symbol's
       * state list and the current state list
       */
      assert(sym->states!=NULL && sym->states->first!=NULL);
      if (!state_conflict_id(sc_curstates,sym->states->first->index))
        sym=NULL;
    } /* if */
  } /* if */

  /* if no symbol with a matching automaton exists, find a variable/function
   * that has no state(s) attached to it
   */
  if (sym==NULL)
    sym=find_symbol(&glbtab,name,fcurrent,-1,NULL);
  return sym;
}

/*  findloc
 *
 *  Returns a pointer to the local symbol (if found) or NULL (if not found).
 *  See add_symbol() how the deepest nesting level is searched first.
 */
SC_FUNC symbol *findloc(const char *name)
{
  return find_symbol(&loctab,name,-1,-1,NULL);
}

SC_FUNC symbol *findconst(const char *name,int *cmptag)
{
  symbol *sym;

  sym=find_symbol(&loctab,name,-1,-1,cmptag);  /* try local symbols first */
  if (sym==NULL || sym->ident!=iCONSTEXPR)     /* not found, or not a constant */
    sym=find_symbol(&glbtab,name,fcurrent,-1,cmptag);
  if (sym==NULL || sym->ident!=iCONSTEXPR)
    return NULL;
  assert(sym->parent==NULL || (sym->usage & uENUMFIELD)!=0);
  /* ^^^ constants have no hierarchy, but enumeration fields may have a parent */
  return sym;
}

SC_FUNC symbol *finddepend(const symbol *parent)
{
  symbol *sym;

  sym=find_symbol_child(&loctab,parent);    /* try local symbols first */
  if (sym==NULL)                            /* not found */
    sym=find_symbol_child(&glbtab,parent);
  return sym;
}

/*  addsym
 *
 *  Adds a symbol to the symbol table (either global or local variables,
 *  or global and local constants).
 */
SC_FUNC symbol *addsym(const char *name,cell addr,int ident,int vclass,int tag,int usage)
{
  symbol entry, **refer;

  /* labels may only be defined once */
  assert(ident!=iLABEL || findloc(name)==NULL);

  /* create an empty referrer list */
  if ((refer=(symbol**)malloc(sizeof(symbol*)))==NULL) {
    error(103);         /* insufficient memory */
    return NULL;
  } /* if */
  *refer=NULL;

  /* first fill in the entry */
  memset(&entry,0,sizeof entry);
  strcpy(entry.name,name);
  entry.addr=addr;
  entry.codeaddr=code_idx;
  entry.vclass=(char)vclass;
  entry.ident=(char)ident;
  entry.tag=tag;
  entry.usage=(char)usage;
  entry.fnumber=-1;     /* assume global visibility (ignored for local symbols) */
  entry.lnumber=fline;
  entry.refer_capacity=1;
  entry.refer=refer;

  /* then insert it in the list */
  return add_symbol(&entry);
}

SC_FUNC symbol *addvariable(const char *name,cell addr,int ident,int vclass,int tag,
                            int dim[],int numdim,int idxtag[],int compound)
{
  symbol *sym;

  /* global variables may only be defined once
   * One complication is that functions returning arrays declare an array
   * with the same name as the function, so the assertion must allow for
   * this special case. Another complication is that variables may be
   * "redeclared" if they are local to an automaton (and findglb() will find
   * the symbol without states if no symbol with states exists).
   */
  assert(vclass!=sGLOBAL || (sym=findglb(name,sGLOBAL))==NULL || (sym->usage & uDEFINE)==0
         || sym->ident==iFUNCTN && sym==curfunc
         || sym->states==NULL && sc_curstates>0);

  if (ident==iARRAY || ident==iREFARRAY) {
    symbol *parent=NULL,*top;
    int level;
    sym=NULL;                   /* to avoid a compiler warning */
    for (level=0; level<numdim; level++) {
      top=addsym(name,addr,ident,vclass,tag,uDEFINE);
      top->dim.array.length=dim[level];
      top->dim.array.level=(short)(numdim-level-1);
      top->x.tags.index=idxtag[level];
      top->parent=parent;
      if (parent)
        parent->child=top;
      if (vclass==sLOCAL || vclass==sSTATIC) {
        top->compound=compound;  /* for multiple declaration/shadowing check */
      } /* if */
      parent=top;
      if (level==0)
        sym=top;
    } /* for */
  } else {
    sym=addsym(name,addr,ident,vclass,tag,uDEFINE);
    if (vclass==sLOCAL || vclass==sSTATIC) {
      sym->compound=compound;    /* for multiple declaration/shadowing check */
    } /* if */
  } /* if */
  return sym;
}

/*  getlabel
 *
 *  Returns te next internal label number. The global variable sc_labnum is
 *  initialized to zero.
 */
SC_FUNC int getlabel(void)
{
  return sc_labnum++;
}

/*  itoh
 *
 *  Converts a number to a hexadecimal string and returns a pointer to that
 *  string. This function is NOT re-entrant.
 */
SC_FUNC char *itoh(ucell val)
{
  static const char hex[16]=
    {'0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f'};
#if PAWN_CELL_SIZE==16
  static char itohstr[5]=
    {'\0','\0','\0','\0','\0'};
  char *ptr=&itohstr[3];
#elif PAWN_CELL_SIZE==32
  static char itohstr[9]=
    {'\0','\0','\0','\0','\0','\0','\0','\0','\0'};
  char *ptr=&itohstr[7];
#elif PAWN_CELL_SIZE==64
  static char itohstr[17]=
    {'\0','\0','\0','\0','\0','\0','\0','\0','\0','\0','\0','\0','\0','\0','\0','\0','\0'};
  char *ptr=&itohstr[15];
#else
  #error Unsupported cell size
#endif

  do {
    *ptr-- = hex[val&(ucell)0x0f];
  } while ((val>>=4)!=0);
  return ptr+1;
}
