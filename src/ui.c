#include "ui.h"
#include "monitor.h"
#include "scheduler.h"
#include "output.h"
#include <ncurses.h>
#include <ctype.h>
#include <locale.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CAP 256
enum { BROWSE, DETAILS, REGISTER };
typedef struct {
    ProcessInfo p;
    JobInfo j;
    int child, adopted;
    unsigned species;
} Entry;
typedef struct {
    Entry items[2 * CAP];
    int n;
} View;
static View frames[2];
typedef char Event[256];
static Event *events;
static size_t event_count, event_capacity;
static int history_error;
static int done(JobStatus s)
{
    return s==JOB_FINISHED || s==JOB_FAILED || s==JOB_CANCELED;
}
typedef struct { int x, body_width; } FishHit;
static FishHit hits[2 * CAP];
static const char *status(JobStatus s)
{
    static const char *names[] = {"queued","running","paused","stopping","finished","failed","canceled"};
    return (unsigned)s < sizeof(names)/sizeof(*names) ? names[s] : "?";
}
static void log_event(const char *fmt, ...)
{
    va_list args;
    if (event_count==event_capacity) {
        size_t capacity=event_capacity ? event_capacity*2 : 64;
        if (capacity<=event_capacity || capacity>SIZE_MAX/sizeof(Event)) {
            history_error=1;
            return;
        }
        Event *grown=realloc(events,capacity*sizeof(Event));
        if (!grown) { history_error=1; return; }
        events=grown;
        event_capacity=capacity;
    }
    va_start(args, fmt);
    vsnprintf(events[event_count++], sizeof(Event), fmt, args);
    va_end(args);
}
static int same(const Entry *a, const Entry *b)
{
    if (a->j.job_id || b->j.job_id)
        return a->j.job_id && a->j.job_id == b->j.job_id;
    return a->p.pid == b->p.pid && a->p.start_time == b->p.start_time;
}
static int find(const View *v, const Entry *item)
{
    for (int i = 0; i < v->n; ++i)
        if (same(v->items+i,item)) return i;
    return -1;
}
static int sample(View *v, const View *old)
{
    ProcessInfo ps[CAP];
    JobInfo jobs[CAP];
    int np = monitor_get_processes(ps,CAP);
    int nj = scheduler_get_jobs(jobs,CAP);
    if (np < 0 || nj < 0) return -1;
    int used[CAP] = {0};
    v->n = 0;
    for (int i=0; i<nj; ++i) {
        Entry e = {.j=jobs[i]};
        if (done(e.j.status))
            continue;
        if (e.j.pid > 0 && (e.j.status == JOB_RUNNING || e.j.status == JOB_PAUSED || e.j.status == JOB_STOPPING))
            for (int k=0; k<np; ++k)
                if (ps[k].pid == e.j.pid) { e.p=ps[k]; used[k]=1; break; }
        v->items[v->n++] = e;
    }
    for (int i=0; i<np; ++i)
        if (!used[i]) v->items[v->n++] = (Entry){.p=ps[i]};
    /* PID 1 is the system root; its direct children form separate families. */
    int parent[2*CAP];
    for (int i=0; i<v->n; ++i) {
        parent[i]=-1;
        const ProcessInfo *p=&v->items[i].p;
        if (p->ppid<=1) continue;
        for (int k=0; k<v->n; ++k) {
            if (k!=i && v->items[k].p.pid==p->ppid) {
                parent[i]=k;
                break;
            }
        }
    }
    for (int i=0; i<v->n; ++i) {
        Entry *e=&v->items[i];
        int root=i;
        for (int hops=0; parent[root]>=0 && hops<v->n; ++hops)
            root=parent[root];
        const ProcessInfo *ancestor=&v->items[root].p;
        e->child=parent[i]>=0;
        e->species=(ancestor->start_time+(unsigned)ancestor->pid)%3;
        int prior=find(old,e);
        if (prior<0) {
            log_event("Observed %.65s",e->j.job_id ? e->j.command : e->p.name);
            continue;
        }
        const Entry *p=old->items+prior;
        if (e->p.pid && e->p.pid==p->p.pid && e->p.start_time==p->p.start_time) {
            if (parent[i]<0 && p->child) {
                e->child=1;
                e->species=p->species;
            }
            e->adopted=p->adopted || p->p.ppid!=e->p.ppid;
            if (p->p.ppid!=e->p.ppid) log_event("PID %d parent %d -> %d",e->p.pid,p->p.ppid,e->p.ppid);
            if (p->p.state!=e->p.state) log_event("PID %d state %c -> %c",e->p.pid,p->p.state,e->p.state);
        }
        if (p->j.status!=e->j.status)
            log_event("Job #%d %s",e->j.job_id,status(e->j.status));
    }
    for (int i=0; i<old->n; ++i) {
        const Entry *previous = &old->items[i];
        if (find(v, previous) >= 0) continue;
        int job = 0;
        while (job < nj && jobs[job].job_id != previous->j.job_id) ++job;
        if (job < nj && jobs[job].term_signal)
            log_event("Job #%d %s (signal %d)",jobs[job].job_id,status(jobs[job].status),jobs[job].term_signal);
        else if (job < nj && done(jobs[job].status) && jobs[job].exit_code>=0)
            log_event("Job #%d %s (exit %d)",jobs[job].job_id,status(jobs[job].status),jobs[job].exit_code);
        else if (job < nj)
            log_event("Job #%d %s", jobs[job].job_id, status(jobs[job].status));
        else
            log_event("No longer observed: %.64s (PID %d)", previous->j.job_id ? previous->j.command : previous->p.name,
                      previous->j.job_id ? previous->j.pid : previous->p.pid);
    }
    return 0;
}
/* Clip untrusted text to one screen row, including partial output records. */
static void label(int y,int x,const char *s,int limit)
{
    for (int i=0; s[i] && i<limit; ++i)
        mvaddch(y,x+i,(unsigned char)s[i]>=32 && (unsigned char)s[i]<127 ? s[i] : ' ');
}
enum { WATER=1, JOBS, JOURNAL, LIVE, ALERT, JOB_FRAME, RESTING };
enum { LOG_PREVIEW_ROWS=6 };
static int palette;

static int ink(int pair)
{
    return palette ? COLOR_PAIR(pair) : A_NORMAL;
}

static void init_palette(void)
{
    if (!has_colors() || start_color()==ERR || COLOR_PAIRS<=RESTING) return;
    /* Cyan, orchid, lemon, spring green, coral, lavender, sky blue. */
    const short vivid[]={51,207,227,48,203,219,75};
    const short base[]={COLOR_CYAN,COLOR_MAGENTA,COLOR_YELLOW,COLOR_GREEN,
                        COLOR_RED,COLOR_MAGENTA,COLOR_BLUE};
    short background=use_default_colors()==OK ? -1 : COLOR_BLACK;
    for (int i=WATER; i<=RESTING; ++i) {
        short fg=COLORS>=256 ? vivid[i-1] : base[i-1]+(COLORS>=16 ? 8 : 0);
        if (init_pair(i,fg,background)==ERR) return;
    }
    palette=1;
}

static void panel(int top,int left,int base,int right,const char *title,int color)
{
    attrset(ink(color));
    mvhline(top,left+1,ACS_HLINE,right-left-1);
    mvhline(base,left+1,ACS_HLINE,right-left-1);
    mvvline(top+1,left,ACS_VLINE,base-top-1);
    mvvline(top+1,right,ACS_VLINE,base-top-1);
    mvaddch(top,left,ACS_ULCORNER);
    mvaddch(top,right,ACS_URCORNER);
    mvaddch(base,left,ACS_LLCORNER);
    mvaddch(base,right,ACS_LRCORNER);
    attron(A_BOLD);
    mvaddnstr(top,left+2,title,right-left-4);
    attrset(A_NORMAL);
}

static void fish_legend(void)
{
    static const struct { int pair; const char *label, *compact; } keys[] = {
        {LIVE, "Green: run", "Run"}, {RESTING, "Blue: sleep/other", "Sleep/other"},
        {JOURNAL, "Yellow: queue", "Queue"},
        {ALERT, "Red: stopped or zombie", "Red: stopped or zombie"},
        {JOBS, "Purple: parent changed", "Purple: parent changed"}
    };
    int needed=1;
    for (size_t i=0;i<sizeof(keys)/sizeof(keys[0]);++i)
        needed+=(int)strlen(keys[i].label)+2;
    int x=1;
    for (size_t i=0; i<sizeof(keys)/sizeof(keys[0]); ++i) {
        const char *text=needed>COLS ? keys[i].compact : keys[i].label;
        attrset(ink(keys[i].pair));
        mvaddstr(1,x,text);
        x+=(int)strlen(text)+2;
    }
    attrset(A_NORMAL);
}

static int fish_ink(const Entry *e)
{
    if (e->p.state=='Z' || e->p.state=='T' ||
        (e->j.job_id && e->j.status==JOB_PAUSED)) return ALERT;
    if (e->j.job_id && e->j.status==JOB_QUEUED) return JOURNAL;
    if (e->adopted) return JOBS;
    if (e->p.state=='R' || (e->j.job_id && e->j.status==JOB_RUNNING)) return LIVE;
    return RESTING;
}
static double seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return t.tv_sec + t.tv_nsec/1e9;
}
/* Paint the backdrop first so passing fish stay in front of the plants. */
static void seabed(int floor,int width,double elapsed)
{
    const char gravel[] = "..  .   :  .    . ";
    attrset(ink(JOURNAL) | A_DIM);
    for (int x=1;x<width-1;++x)
        mvaddch(floor,x,gravel[(x-1)%(sizeof(gravel)-1)]);
    mvaddstr(floor,width/3,"(_)");
    mvaddstr(floor,2*width/3,"(__)");

    int roots[]={4,9,width-11,width-6};
    for (int i=0;i<4;++i) {
        int height=(i==0 || i==3) ? 4 : 2;
        int bend=((int)(elapsed*1.4)+i)%2;
        attrset(ink(LIVE) | (height==4 ? A_NORMAL : A_DIM));
        mvaddch(floor,roots[i],'|');
        for (int h=1;h<=height;++h) {
            int side=(h+bend)%2;
            mvaddch(floor-h,roots[i]+side,side ? ')' : '(');
            if (h==2) mvaddch(floor-h,roots[i]+(side ? 2 : -1),side ? '/' : '\\');
        }
    }

    attrset(ink(WATER) | A_DIM);
    int travel=floor-5;
    for (int i=0;i<3;++i) {
        int rise=((int)(elapsed*1.6)+3*i)%travel;
        int x=(i%2 ? width-14 : 13)+rise%3;
        mvaddch(floor-2-rise,x,rise%3 ? '.' : 'o');
    }
    attrset(A_NORMAL);
}

/* Family, size, direction. Fry retain the same markings with a shorter body. */
static const char *const fish_shape[3][2][2]={
    {{"<o)))><","><(((o>"},{"<o)><","><(o>"}},
    {{"<o===><","><===o>"},{"<o=><","><=o>"}},
    {{"<o:::><","><:::o>"},{"<o:><","><:o>"}}
};
enum { FISH_ROWS=2 };
static void aquarium(const View *v,int first,int lanes,int split,int sel,double elapsed)
{
    int cell=split/2;
    for (int i=first; i<v->n && i<first+lanes; ++i) {
        const Entry *e=v->items+i;
        int slot=i-first, y=3+(slot/2)*FISH_ROWS;
        int span=cell-14;
        double speed=e->p.cpu_usage>100 ? 12 : 2+e->p.cpu_usage/10;
        int phase=((int)(elapsed*speed)+(i*11))%(2*span);
        int right=phase<span;
        int offset=right ? phase : 2*span-phase;
        if (e->p.state=='Z' || e->p.state=='T' || (e->j.job_id && e->j.status!=JOB_RUNNING))
            offset=i%span;
        int x=2+(slot%2)*cell+offset;
        attrset(ink(fish_ink(e)) | (sel==i ? A_BOLD : A_NORMAL));
        hits[i]=(FishHit){.x=x};
        int width;
        if (e->j.job_id && e->j.status==JOB_QUEUED) {
            mvaddstr(y,x,"(o)");
            width=3;
        } else {
            const char *shape=fish_shape[e->species][e->child][right];
            mvaddstr(y,x,shape);
            width=(int)strlen(shape);
            hits[i].body_width=width;
            const char *mark=e->p.state=='Z' ? " Z" :
                (e->p.state=='T' || (e->j.job_id && e->j.status==JOB_PAUSED)) ? " ||" : "";
            mvaddstr(y,x+width,mark);
            width+=(int)strlen(mark);
        }
        const char *name=e->p.name[0] ? e->p.name : e->j.command;
        int left=1+(slot%2)*cell, limit=cell-2;
        int length=(int)strlen(name);
        int shown=length<limit ? length : limit;
        int nx=x+(width-shown)/2;
        if (nx<left) nx=left;
        if (nx>left+limit-shown) nx=left+limit-shown;
        int name_y=y+1;
        attrset(A_NORMAL);
        label(name_y,nx,name,shown);
        if (length>shown) mvaddstr(name_y,nx+shown-3,"...");
        attrset(ink(fish_ink(e)));
        y=3+slot;
        if (sel==i) attron(A_REVERSE);
        char line[128];
        if (e->j.job_id && e->j.status == JOB_QUEUED) {
            SchedulerDecision d = {0};
            scheduler_get_decision(e->j.job_id, &d);
            snprintf(line,sizeof(line),"#%d QUEUED %.1fs %s %.1f %.45s", e->j.job_id,
                     d.wait_ms/1000.0, d.protected_wait ? "protected" : d.samples ? "HRRN" : "FIFO",
                     d.ratio, e->j.command);
        } else if (e->j.job_id) snprintf(line,sizeof(line),"#%d %-8s %.65s", e->j.job_id,status(e->j.status),e->j.command);
        else snprintf(line,sizeof(line),"%d %c %.65s",e->p.pid,e->p.state,e->p.name);
        label(y,split+2,line,COLS-split-3);
        attrset(A_NORMAL);
    }
}
static const char *process_state(char state)
{
    switch (state) {
    case 'R': return "running/runnable";
    case 'T': return "stopped";
    case 'S': return "sleeping";
    case 'Z': return "zombie";
    case 'D': return "uninterruptible sleep";
    default: return "other";
    }
}
/* Render new records once; copy the visible columns when the viewport changes. */
enum { CONSOLE_ROWS=256, CONSOLE_COLS=PA_LOG_TEXT_MAX+4 };
static struct {
    WINDOW *pad;
    int job, next, count;
    uint64_t last;
} console;

static void draw_output(int job,int top,int x,int width,int height)
{
    static OutputLog batch[CONSOLE_ROWS];
    if (!console.pad) console.pad=newpad(CONSOLE_ROWS,CONSOLE_COLS);
    if (!console.pad) {
        label(top,x,"Output buffer unavailable",width);
        return;
    }
    if (console.job!=job) {
        console.job=job;
        console.next=console.count=0;
        console.last=0;
    }
    int n=output_get_log(job,batch,CONSOLE_ROWS);
    if (n<0) {
        label(top,x,"Output unavailable",width);
        return;
    }
    for (int i=0;i<n;++i) {
        const OutputLog *rec=&batch[i];
        if (rec->sequence<=console.last) continue;
        int row=console.next;
        wmove(console.pad,row,0);
        wclrtoeol(console.pad);
        int err=rec->stream==OUTPUT_STDERR;
        wattrset(console.pad,ink(err ? ALERT : LIVE) | A_BOLD);
        waddstr(console.pad,err ? "ERR " : "OUT ");
        wattrset(console.pad,A_NORMAL);
        for (size_t j=0;j<sizeof(rec->text)-1 && rec->text[j];++j) {
            unsigned char c=(unsigned char)rec->text[j];
            waddch(console.pad,c>=32 && c<127 ? c : ' ');
        }
        console.last=rec->sequence;
        console.next=(row+1)%CONSOLE_ROWS;
        if (console.count<CONSOLE_ROWS) ++console.count;
    }
    int visible=console.count<height ? console.count : height;
    if (!visible) label(top,x,"Waiting for output...",width);
    int cols=width<CONSOLE_COLS ? width : CONSOLE_COLS;
    for (int i=0;i<visible;++i) {
        int row=(console.next-visible+i+CONSOLE_ROWS)%CONSOLE_ROWS;
        copywin(console.pad,stdscr,row,0,top+i,x,top+i,x+cols-1,0);
    }
}
static void details(const Entry *e,int bottom,int split)
{
    int x=split+2, width=COLS-x-1;
    char line[128];
    for (int y=2; y<bottom; ++y) mvhline(y,split,' ',COLS-split);

    label(3,x,e->j.job_id ? e->j.command : e->p.name,width);
    if (e->p.pid) {
        snprintf(line,sizeof(line),"PID %d  PPID %d  %c: %s",e->p.pid,e->p.ppid,e->p.state,process_state(e->p.state));
        label(4,x,line,width);
        snprintf(line,sizeof(line),"CPU %.1f%%  RSS %ld KiB",e->p.cpu_usage,e->p.memory_kb);
        label(5,x,line,width);
    }
    if (e->adopted) label(10,x,"Parent changed (observed)",width);
    if (!e->j.job_id) {
        label(8,x,"Observed process (read only)",width);
        label(9,x,"Output unavailable",width);
        return;
    }
    int n=snprintf(line,sizeof(line),"Job #%d  %s",e->j.job_id,status(e->j.status));
    if (e->j.term_signal) snprintf(line+n,sizeof(line)-n,"  signal %d",e->j.term_signal);
    else if (done(e->j.status) && e->j.exit_code>=0) snprintf(line+n,sizeof(line)-n,"  exit %d",e->j.exit_code);
    else if (!e->p.pid && e->j.pid) snprintf(line+n,sizeof(line)-n,"  PID %d",e->j.pid);
    label(6,x,line,width);
    /* Timing and log location, kept short enough for the narrow side panel. */
    JobTimes t;
    if (scheduler_get_job_times(e->j.job_id,&t)==0) {
        char started[16]="--:--:--", ended[16]="--:--:--";
        struct tm tm;
        if (t.start_time.tv_sec && localtime_r(&t.start_time.tv_sec,&tm)) strftime(started,sizeof(started),"%H:%M:%S",&tm);
        if (t.end_time.tv_sec && localtime_r(&t.end_time.tv_sec,&tm)) strftime(ended,sizeof(ended),"%H:%M:%S",&tm);
        snprintf(line,sizeof(line),"Run %.1fs  Wait %.1fs  Paused %.1fs",t.run_seconds,t.wait_seconds,t.paused_seconds);
        label(7,x,line,width);
        snprintf(line,sizeof(line),"Time %s -> %s",started,ended);
        SchedulerDecision d;
        if (scheduler_get_decision(e->j.job_id,&d)==0 && d.samples)
            snprintf(line,sizeof(line),"%s %.2f | est %.2fs (%s n=%zu)",
                     d.protected_wait ? "Protected" : "HRRN",d.ratio,d.estimate_ms/1000.0,
                     d.global_estimate ? "all" : "same",d.samples);
        label(8,x,line,width);
    }
    char dir[256];
    if (scheduler_get_log_dir(dir,sizeof(dir))==0) {
        const char *run=strrchr(dir,'/');
        run=run ? run+1 : dir;
        if ((int)strlen(dir)+16<width) run=dir;   /* full path when it fits */
        snprintf(line,sizeof(line),"Log %.100s/job-%d.*",run,e->j.job_id);
    } else
        snprintf(line,sizeof(line),"Log files off (memory only)");
    attrset(A_DIM);
    label(9,x,line,width);
    attrset(A_NORMAL);
    draw_output(e->j.job_id,10,x,width,bottom-11);
}
static int submit(char *input,int priority)
{
    const char *argv[PA_COMMAND_MAX/2+2];
    int argc=0;
    char *save=NULL;
    for (char *p=strtok_r(input," \t",&save); p; p=strtok_r(NULL," \t",&save)) argv[argc++]=p;
    argv[argc]=NULL;
    return argc ? scheduler_add_job(argv,priority) : -EINVAL;
}
int ui_run(void)
{
    setlocale(LC_CTYPE,"");
    if (!initscr()) return -EIO;
    init_palette();
    cbreak(); noecho(); keypad(stdscr,TRUE); curs_set(0); timeout(80);
    mouseinterval(0); mousemask(BUTTON1_PRESSED,NULL);
    int submitted_job=0;
    int log_focus=1, wide=0;
    size_t log_top=SIZE_MAX; /* Follow the newest event until the user scrolls. */
    int active=0,sel=0,mode=BROWSE,priority=SCHEDULER_AUTO_PRIORITY;
    char input[PA_COMMAND_MAX]="";
    SystemInfo sys={0};
    {
        char dir[256];
        if (scheduler_get_log_dir(dir,sizeof(dir))==0) log_event("Job logs: %s",dir);
        else log_event("Job log files off (memory only)");
    }
    int system_ok=0,stale=0;
    double start=seconds(),next=start;
    for (;;) {
        double now=seconds();
        View *v=&frames[active];
        if (now>=next) {
            View *fresh=&frames[1-active];
            stale=sample(fresh,v)<0;
            if (!stale) {
                int selected=sel<v->n ? find(fresh,v->items+sel) : -1;
                if (submitted_job) {
                    for (int i=0;i<fresh->n;++i) {
                        if (fresh->items[i].j.job_id==submitted_job) {
                            selected=i;
                            break;
                        }
                    }
                    submitted_job=0;
                }
                if (selected<0 && mode==DETAILS) {
                    mode=BROWSE;
                    if (!log_focus) wide=0;
                    log_focus=1;
                }
                sel=selected<0 ? 0 : selected;
                active=1-active; v=fresh;
            }
            system_ok=monitor_get_system_info(&sys)==0;
            next=now+0.35;
        }
        erase();
        if (COLS<76 || LINES<21) {
            mvaddnstr(0,0,"Resize to 76x21 or larger. q quits.",COLS-1);
            refresh();
            if (getch()=='q') break;
            continue;
        }
        int bottom=LINES-LOG_PREVIEW_ROWS-3, lanes=((bottom-5)/FISH_ROWS)*2,split=(COLS*69+50)/100;
        size_t page=(size_t)(LINES-3);
        size_t last=event_count>page ? event_count-page : 0;
        size_t top=log_top<last ? log_top : last;
        if (wide) {
            if (log_focus) {
                panel(0,0,LINES-2,COLS-1," Event Log | Wide ",JOURNAL);
                for (size_t i=0;i<page && top+i<event_count;++i)
                    label(1+(int)i,2,events[top+i],COLS-4);
                mvaddnstr(LINES-1,0,"Up/Down scroll | PgUp/PgDn page | Home oldest | End live | w/Esc back",COLS-1);
                if (history_error) mvaddstr(0,24,"History storage full");
            } else {
                details(v->items+sel,LINES-1,0);
                panel(0,0,LINES-2,COLS-1," Output Console | Wide ",JOB_FRAME);
                mvaddstr(LINES-1,0,"w/Esc back | q quit");
            }
            refresh();
            int key=getch();
            if (key=='q' || key=='Q') break;
            if (key=='w' || key==27) wide=0;
            if (log_focus) {
                if (key==KEY_HOME) log_top=0;
                if (key==KEY_END) log_top=SIZE_MAX;
                if (key==KEY_UP && top) log_top=top-1;
                if (key==KEY_PPAGE) log_top=top>page ? top-page : 0;
                if (key==KEY_DOWN) log_top=top<last ? top+1 : SIZE_MAX;
                if (key==KEY_NPAGE) log_top=last-top>page ? top+page : SIZE_MAX;
            }
            continue;
        }
        int first=sel/lanes*lanes;
        int end=first+lanes<v->n ? first+lanes : v->n;
        attrset(ink(WATER) | A_BOLD);
        mvaddstr(0,1,"PROCESS AQUARIUM");
        attrset(A_NORMAL);
        if (system_ok) mvprintw(0,22,"CPU %.1f%%   MEM %ld/%ld KiB",sys.cpu_usage,sys.used_memory,sys.total_memory);
        fish_legend();
        seabed(bottom-2,split,now-start);
        aquarium(v,first,lanes,split,sel,now-start);
        if (mode==DETAILS && sel<v->n) details(v->items+sel,bottom,split);
        if (mode!=REGISTER) {
            panel(2,0,bottom-1,split-1," Aquarium ",WATER);
            panel(2,split,bottom-1,COLS-1,mode==DETAILS ?
                  (log_focus ? " Output Console " : " Output Console [w] ") : " Jobs / Processes ",JOB_FRAME);
            if (mode==BROWSE) {
                char pager[40];
                int pages=(v->n+lanes-1)/lanes;
                snprintf(pager,sizeof(pager)," < %d / %d > ",pages ? first/lanes+1 : 0,pages);
                attrset(ink(JOB_FRAME) | A_BOLD);
                mvaddstr(bottom-1,COLS-2-(int)strlen(pager),pager);
                attrset(A_NORMAL);
            }
        }
        if (mode==REGISTER) {
            for (int y=2;y<bottom;++y) mvhline(y,0,' ',COLS);
            panel(2,0,bottom-1,COLS-1," Register job ",JOB_FRAME);
            mvaddstr(3,2,"Space-separated arguments | Enter submits | Esc cancels");
            mvaddstr(5,2,"Automatic scheduling (HRRN)");
            size_t len=strlen(input), room=(size_t)COLS-6;
            label(7,2,input+(len>room ? len-room : 0),COLS-4);
        }
        panel(bottom,0,LINES-2,COLS-1,history_error ? " Event Log | history storage full " : stale ? " Event Log | snapshot unavailable " : log_focus ? " Event Log [w] " : " Event Log [l] ",JOURNAL);
        size_t tail=event_count>LOG_PREVIEW_ROWS ? event_count-LOG_PREVIEW_ROWS : 0;
        for (size_t i=tail;i<event_count;++i)
            label(bottom+1+(int)(i-tail),2,events[i],COLS-4);
        if (mode==REGISTER)
            mvaddstr(LINES-1,0,"Type command | Enter submit | Esc cancel");
        else
            mvaddnstr(LINES-1,0,COLS>=88 ?
                      "Arrows/Enter view | a add job | p pause | r resume | c cancel | l log w wide q quit" :
                      "Enter view  a add job  p pause  r resume  c cancel  l log  w wide  q",COLS-1);
        refresh();
        int k=getch();
        if (mode==REGISTER) {
            size_t len=strlen(input);
            if (k==27) { mode=BROWSE; log_focus=1; }

            else if (k=='\n' || k==KEY_ENTER) {
                char copy[sizeof(input)];
                strcpy(copy,input);
                int id=submit(copy,priority);
                if (id<0) log_event("Register: %s",strerror(-id));
                else {log_event("Registered job #%d",id); submitted_job=id; mode=BROWSE; next=0;}
            } else if ((k==KEY_BACKSPACE || k==127 || k==8) && len) input[len-1]=0;
            else if (k>=32 && k<127 && len+1<sizeof(input)) {input[len]=(char)k; input[len+1]=0;}
            continue;
        }
        if (k=='q' || k=='Q') break;
        if (k==27) { mode=BROWSE; log_focus=1; }
        if (k=='l') { log_focus=1; continue; }
        if (k=='w') { wide=1; continue; }
        if (k=='a') {mode=REGISTER; input[0]=0; priority=SCHEDULER_AUTO_PRIORITY;}

        if (v->n && k=='\t') sel=(sel+1)%v->n;
        if (k==KEY_DOWN && sel+1<v->n) ++sel;
        if (k==KEY_UP && sel>0) --sel;
        if (k==KEY_RIGHT && end<v->n) sel=end;
        if (k==KEY_LEFT && first>0) sel=first-lanes;
        if (v->n && (k=='\n' || k==KEY_ENTER)) {mode=DETAILS; log_focus=0;}
        if (k==KEY_MOUSE) {
            MEVENT m;
            if (getmouse(&m)!=OK || !(m.bstate&BUTTON1_PRESSED)) continue;
            int row=m.y-3;
            if (m.x<1 || m.x>=split-1 || row<0 ||
                row>=(lanes/2)*FISH_ROWS || row%FISH_ROWS!=0) continue;
            int i=first+2*(row/FISH_ROWS)+(m.x>=split/2);
            if (i>=v->n) continue;
            int col=m.x-hits[i].x;
            if (col<0 || col>=hits[i].body_width) continue;
            sel=i;
            mode=DETAILS;
            log_focus=0;
        }
        if (v->n && (k=='p' || k=='r' || k=='c')) {
            int id=v->items[sel].j.job_id;
            if (!id) {log_event("Observed: read only. Press a to add a job for p/r/c."); continue;}
            int rc=k=='p' ? scheduler_pause_job(id) : k=='r' ? scheduler_resume_job(id) : scheduler_stop_job(id);
            log_event("Job #%d: %s",id,rc<0 ? strerror(-rc) : "request accepted");
            next=0;
        }
    }
    if (console.pad) delwin(console.pad);
    memset(&console,0,sizeof(console));
    free(events);
    events=NULL;
    event_count=event_capacity=0;
    history_error=0;
    endwin();
    return 0;
}
