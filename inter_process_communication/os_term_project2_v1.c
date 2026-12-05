#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <signal.h>
#include <string.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/wait.h>
#include <sys/time.h>

// ============================================================================
// 1. 시스템 파라미터 및 상수 정의
// ============================================================================
#define NUM_CHILDREN        10       // 사용자 프로세스 수
#define TIME_QUANTUM        3        // 라운드 로빈 타임 퀀텀 (틱)
#define MAX_TICKS           10000    // 총 시뮬레이션 틱
#define PAGE_SIZE           4096     // 4KB 페이지 크기 (Offset: 12 bits)
#define NUM_PAGES_PER_PROC  16       // 프로세스당 가상 페이지 수 (0 ~ 15)
#define NUM_PHYSICAL_FRAMES 32       // 전체 물리 프레임 수 (Swapping 유도)
#define REQ_PAGES_PER_TICK  10       // 틱당 메모리 접근 요청 수
#define AGING_THRESHOLD     10       // 스케줄러 에이징 한계치

#define MSG_STOP            -1
#define DUMP_BUF_SIZE       8192

// ============================================================================
// 2. 가상 메모리 자료구조 정의
// ============================================================================
typedef struct {
    int frame_number;                // 물리 프레임 번호 (0 ~ 31)
    bool valid;                      // 유효 비트 (Memory Resident 여부)
    bool dirty;                      // 수정 비트 (Write 시 1)
    unsigned int last_access_tick;   // LRU 카운터 (참조 틱)
} PageTableEntry;

typedef struct {
    int allocated_pid_idx;           // 현재 프레임을 점유한 프로세스 인덱스 (-1: Free)
    int page_number;                 // 점유 중인 가상 페이지 번호
} FrameInfo;

// IPC 메모리 요청 메시지 구조체
typedef struct {
    long mtype;                      // 수신 타깃 PID
    int child_idx;                   // 자식 프로세스 인덱스
    int access_pages[REQ_PAGES_PER_TICK]; // 접근 요청 가상 페이지 번호들
    int is_write[REQ_PAGES_PER_TICK];     // 읽기(0) / 쓰기(1) 플래그
} MemAccessMsg;

// ============================================================================
// 3. 프로세스 및 스케줄러 자료구조 (Term Project 1 계승)
// ============================================================================
typedef enum { READY, RUNNING, WAITING } ProcessState;
typedef enum { QUEUE_NONE, QUEUE_HIGH, QUEUE_LOW, QUEUE_WAIT } QueueLocation;

typedef struct {
    pid_t pid;
    int child_idx;
    ProcessState state;
    QueueLocation queue_location;
    int priority_level;
    int cpu_burst;
    int io_burst;
    int remaining_quantum;
    
    // Virtual Memory: 프로세스별 독립 페이지 테이블
    PageTableEntry page_table[NUM_PAGES_PER_PROC];
    int page_fault_count;
    int memory_access_count;
} PCB;

// Level 0 AVL Tree 노드
typedef struct AVLNode {
    int process_idx;
    unsigned long sequence;
    int height;
    struct AVLNode *left;
    struct AVLNode *right;
} AVLNode;

// Level 1 Linked List 노드
typedef struct ListNode {
    int process_idx;
    struct ListNode *next;
} ListNode;

typedef struct {
    ListNode *head;
    ListNode *tail;
} LowQueue;

typedef struct {
    int data[NUM_CHILDREN];
    int front;
    int rear;
    int count;
} WaitQueue;

typedef struct {
    int msqid;
    int dump_fd;
    int tick_count;
    int running_idx;
    PCB pcb[NUM_CHILDREN];
    
    // Scheduler Queues
    AVLNode *high_root;
    LowQueue low_queue;
    WaitQueue wait_queue;
    unsigned long enqueue_sequence;
    
    // Virtual Memory Subsystem
    FrameInfo frames[NUM_PHYSICAL_FRAMES];
    int free_frames[NUM_PHYSICAL_FRAMES];
    int free_frame_count;
    
    // 통계 지표
    unsigned long total_page_faults;
    unsigned long total_mem_accesses;
} SystemKernel;

static SystemKernel sys;
static volatile sig_atomic_t pending_ticks = 0;

// ============================================================================
// 4. 저수준 파일 출력 및 유틸리티
// ============================================================================
static bool write_all(int fd, const char *buf, size_t len) {
    size_t written = 0;
    while (written < len) {
        ssize_t ret = write(fd, buf + written, len - written);
        if (ret < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        written += (size_t)ret;
    }
    return true;
}

static int random_between(int min, int max) {
    return min + rand() % (max - min + 1);
}

// ============================================================================
// 5. 가상 메모리 관리 및 LRU Swapping 모듈
// ============================================================================
static void vm_init(void) {
    sys.free_frame_count = NUM_PHYSICAL_FRAMES;
    for (int i = 0; i < NUM_PHYSICAL_FRAMES; i++) {
        sys.free_frames[i] = i;
        sys.frames[i].allocated_pid_idx = -1;
        sys.frames[i].page_number = -1;
    }
    sys.total_page_faults = 0;
    sys.total_mem_accesses = 0;
}

// LRU Victim 선정 알고리즘
static int vm_find_lru_victim(void) {
    unsigned int oldest_tick = 0xFFFFFFFF;
    int victim_frame = -1;

    for (int f = 0; f < NUM_PHYSICAL_FRAMES; f++) {
        int p_idx = sys.frames[f].allocated_pid_idx;
        int page_num = sys.frames[f].page_number;
        if (p_idx >= 0 && page_num >= 0) {
            unsigned int last_tick = sys.pcb[p_idx].page_table[page_num].last_access_tick;
            if (last_tick < oldest_tick) {
                oldest_tick = last_tick;
                victim_frame = f;
            }
        }
    }
    return (victim_frame == -1) ? 0 : victim_frame;
}

// MMU 주소 변환 및 요구 페이징 핸들러
static void vm_handle_memory_access(int p_idx, int virt_page, bool is_write, char *log_out, size_t log_size) {
    sys.total_mem_accesses++;
    sys.pcb[p_idx].memory_access_count++;
    
    // 가상 주소 합성 (가상 오프셋은 무작위 지정)
    int offset = random_between(0, PAGE_SIZE - 1);
    unsigned int va = ((unsigned int)virt_page << 12) | (unsigned int)offset;
    unsigned int pa = 0;
    
    PageTableEntry *pte = &sys.pcb[p_idx].page_table[virt_page];
    int assigned_frame = -1;
    char event_desc[128] = "HIT";

    if (!pte->valid) {
        // [Page Fault 발생]
        sys.total_page_faults++;
        sys.pcb[p_idx].page_fault_count++;
        
        if (sys.free_frame_count > 0) {
            // Free Frame 할당
            assigned_frame = sys.free_frames[--sys.free_frame_count];
            snprintf(event_desc, sizeof(event_desc), "FAULT(Alloc Free Frame %d)", assigned_frame);
        } else {
            // Free Frame 부재 -> LRU Swapping
            int victim_frame = vm_find_lru_victim();
            int victim_pid = sys.frames[victim_frame].allocated_pid_idx;
            int victim_page = sys.frames[victim_frame].page_number;
            
            // 기존 페이지 테이블 엔트리 무효화 (Swap-Out)
            sys.pcb[victim_pid].page_table[victim_page].valid = false;
            sys.pcb[victim_pid].page_table[victim_page].frame_number = -1;
            
            assigned_frame = victim_frame;
            snprintf(event_desc, sizeof(event_desc), "FAULT(Swap-out P%d:Page%d -> Assign Frame %d)", 
                     victim_pid, victim_page, assigned_frame);
        }
        
        // 새 프레임 매핑 및 PTE 갱신 (Swap-In)
        pte->frame_number = assigned_frame;
        pte->valid = true;
        pte->dirty = false;
        sys.frames[assigned_frame].allocated_pid_idx = p_idx;
        sys.frames[assigned_frame].page_number = virt_page;
    } else {
        assigned_frame = pte->frame_number;
    }

    // 접근 시각 및 Dirty 비트 갱신
    pte->last_access_tick = sys.tick_count;
    if (is_write) pte->dirty = true;
    
    // 물리 주소 계산: PA = (Frame# << 12) | Offset
    pa = ((unsigned int)assigned_frame << 12) | (unsigned int)offset;

    snprintf(log_out, log_size, "    [VA: 0x%05X -> PA: 0x%05X] Page:%2d Frame:%2d %s (%s)\n",
             va, pa, virt_page, assigned_frame, is_write ? "WRITE" : "READ ", event_desc);
}

// ============================================================================
// 6. 스케줄러 큐 관리 (AVL Tree / Linked List / Wait Queue - TP1 계승)
// ============================================================================
static int avl_height(AVLNode *node) { return node ? node->height : 0; }
static int max_int(int a, int b) { return (a > b) ? a : b; }
static void avl_update_height(AVLNode *node) {
    if (node) node->height = 1 + max_int(avl_height(node->left), avl_height(node->right));
}
static int avl_balance_factor(AVLNode *node) {
    return node ? avl_height(node->left) - avl_height(node->right) : 0;
}
static AVLNode *avl_rotate_right(AVLNode *y) {
    AVLNode *x = y->left; AVLNode *T2 = x->right;
    x->right = y; y->left = T2;
    avl_update_height(y); avl_update_height(x);
    return x;
}
static AVLNode *avl_rotate_left(AVLNode *x) {
    AVLNode *y = x->right; AVLNode *T2 = y->left;
    y->left = x; x->right = T2;
    avl_update_height(x); avl_update_height(y);
    return y;
}
static AVLNode *avl_insert(AVLNode *node, int process_idx, unsigned long seq) {
    if (!node) {
        AVLNode *n = (AVLNode *)malloc(sizeof(AVLNode));
        n->process_idx = process_idx; n->sequence = seq;
        n->height = 1; n->left = n->right = NULL;
        return n;
    }
    if (seq < node->sequence) node->left = avl_insert(node->left, process_idx, seq);
    else node->right = avl_insert(node->right, process_idx, seq);
    avl_update_height(node);
    int bf = avl_balance_factor(node);
    if (bf > 1 && seq < node->left->sequence) return avl_rotate_right(node);
    if (bf < -1 && seq > node->right->sequence) return avl_rotate_left(node);
    if (bf > 1 && seq > node->left->sequence) {
        node->left = avl_rotate_left(node->left); return avl_rotate_right(node);
    }
    if (bf < -1 && seq < node->right->sequence) {
        node->right = avl_rotate_right(node->right); return avl_rotate_left(node);
    }
    return node;
}
static AVLNode *avl_delete_min(AVLNode *node, int *out_process_idx) {
    if (!node) return NULL;
    if (!node->left) {
        *out_process_idx = node->process_idx;
        AVLNode *r = node->right; free(node); return r;
    }
    node->left = avl_delete_min(node->left, out_process_idx);
    avl_update_height(node);
    return node;
}

static void ready_enqueue_high(int p_idx) {
    sys.pcb[p_idx].state = READY;
    sys.pcb[p_idx].queue_location = QUEUE_HIGH;
    sys.pcb[p_idx].priority_level = 0;
    sys.pcb[p_idx].remaining_quantum = TIME_QUANTUM;
    sys.high_root = avl_insert(sys.high_root, p_idx, ++sys.enqueue_sequence);
}

static void low_enqueue(int p_idx) {
    sys.pcb[p_idx].state = READY;
    sys.pcb[p_idx].queue_location = QUEUE_LOW;
    sys.pcb[p_idx].priority_level = 1;
    sys.pcb[p_idx].remaining_quantum = TIME_QUANTUM;
    ListNode *n = (ListNode *)malloc(sizeof(ListNode));
    n->process_idx = p_idx; n->next = NULL;
    if (sys.low_queue.tail) sys.low_queue.tail->next = n;
    else sys.low_queue.head = n;
    sys.low_queue.tail = n;
}

static int low_dequeue(void) {
    if (!sys.low_queue.head) return -1;
    ListNode *n = sys.low_queue.head;
    int idx = n->process_idx;
    sys.low_queue.head = n->next;
    if (!sys.low_queue.head) sys.low_queue.tail = NULL;
    free(n);
    return idx;
}

static void wait_queue_init(void) { sys.wait_queue.front = sys.wait_queue.rear = sys.wait_queue.count = 0; }
static void wait_enqueue(int p_idx) {
    if (sys.wait_queue.count >= NUM_CHILDREN) return;
    sys.pcb[p_idx].state = WAITING;
    sys.pcb[p_idx].queue_location = QUEUE_WAIT;
    sys.wait_queue.data[sys.wait_queue.rear] = p_idx;
    sys.wait_queue.rear = (sys.wait_queue.rear + 1) % NUM_CHILDREN;
    sys.wait_queue.count++;
}

// ============================================================================
// 7. 자식 프로세스 루틴 (User Process: 틱당 10개 페이지 접근 요청 생성)
// ============================================================================
static void child_process_routine(int msqid, int my_idx) {
    srand((unsigned int)(time(NULL) ^ (getpid() << 16)));
    pid_t my_pid = getpid();
    MemAccessMsg msg;

    while (1) {
        // 부모로부터 실행 틱 신호 대기
        if (msgrcv(msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), (long)my_pid, 0) < 0) {
            if (errno == EINTR) continue;
            break;
        }

        // 시뮬레이션 종료 판별
        if (msg.child_idx == MSG_STOP) {
            _exit(EXIT_SUCCESS);
        }

        // 10개 가상 페이지 접근 패턴 생성 (80% 확률로 0~3 국소 페이지 참조 - Locality 구현)
        for (int i = 0; i < REQ_PAGES_PER_TICK; i++) {
            if (rand() % 100 < 80) {
                msg.access_pages[i] = random_between(0, 3); // Hot working set
            } else {
                msg.access_pages[i] = random_between(4, NUM_PAGES_PER_PROC - 1); // Cold set
            }
            msg.is_write[i] = (rand() % 100 < 30) ? 1 : 0; // 30% 확률로 Write
        }

        // 부모 커널로 10개 페이지 접근 요청 회신 (mtype = 1)
        msg.mtype = 1;
        msg.child_idx = my_idx;
        while (msgsnd(msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), 0) < 0) {
            if (errno == EINTR) continue;
            break;
        }
    }
    _exit(EXIT_SUCCESS);
}

// ============================================================================
// 8. 시뮬레이션 매 틱 실행 파이프라인
// ============================================================================
static void timer_handler(int sig) { (void)sig; pending_ticks++; }

static void run_scheduler_tick(void) {
    sys.tick_count++;
    char dump_buf[DUMP_BUF_SIZE];
    int buf_offset = 0;

    // (1) I/O 큐 갱신
    int io_count = sys.wait_queue.count;
    for (int i = 0; i < io_count; i++) {
        int p_idx = sys.wait_queue.data[sys.wait_queue.front];
        sys.wait_queue.front = (sys.wait_queue.front + 1) % NUM_CHILDREN;
        sys.wait_queue.count--;

        sys.pcb[p_idx].io_burst--;
        if (sys.pcb[p_idx].io_burst <= 0) {
            sys.pcb[p_idx].cpu_burst = random_between(3, 9);
            sys.pcb[p_idx].io_burst = random_between(2, 6);
            ready_enqueue_high(p_idx);
        } else {
            sys.wait_queue.data[sys.wait_queue.rear] = p_idx;
            sys.wait_queue.rear = (sys.wait_queue.rear + 1) % NUM_CHILDREN;
            sys.wait_queue.count++;
        }
    }

    // (2) 디스패치 (Level 0 우선, 없으면 Level 1)
    if (sys.running_idx < 0) {
        if (sys.high_root) {
            sys.high_root = avl_delete_min(sys.high_root, &sys.running_idx);
        } else {
            sys.running_idx = low_dequeue();
        }
    }

    if (sys.running_idx < 0) return; // CPU Idle (모두 I/O 대기)

    int cur_idx = sys.running_idx;
    PCB *cur_proc = &sys.pcb[cur_idx];
    cur_proc->state = RUNNING;

    // (3) IPC 통신: 자식에게 틱 권한 부여 및 10개 페이지 요청 수신
    MemAccessMsg msg;
    msg.mtype = (long)cur_proc->pid;
    msg.child_idx = cur_idx;
    msgsnd(sys.msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), 0);

    // 자식의 메모리 요청 회신 수신
    msgrcv(sys.msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), 1, 0);

    // 덤프 헤더 작성
    buf_offset += snprintf(dump_buf + buf_offset, sizeof(dump_buf) - buf_offset,
                           "[Tick %05d] Process P%d (PID:%d) Scheduled | Rem Quantum:%d, Rem Burst:%d\n",
                           sys.tick_count, cur_idx, (int)cur_proc->pid, 
                           cur_proc->remaining_quantum - 1, cur_proc->cpu_burst - 1);

    // (4) MMU 가상 메모리 변환 및 요구 페이징 시뮬레이션
    for (int req = 0; req < REQ_PAGES_PER_TICK; req++) {
        char mem_log[256];
        vm_handle_memory_access(cur_idx, msg.access_pages[req], msg.is_write[req] == 1,
                                mem_log, sizeof(mem_log));
        buf_offset += snprintf(dump_buf + buf_offset, sizeof(dump_buf) - buf_offset, "%s", mem_log);
    }

    // (5) 저수준 파일 덤프 쓰기
    write_all(sys.dump_fd, dump_buf, (size_t)buf_offset);

    // (6) 버스트 및 퀀텀 차감, 큐 전이
    cur_proc->cpu_burst--;
    cur_proc->remaining_quantum--;

    if (cur_proc->cpu_burst <= 0) {
        wait_enqueue(cur_idx);
        sys.running_idx = -1;
    } else if (cur_proc->remaining_quantum <= 0) {
        low_enqueue(cur_idx); // 타임 퀀텀 소진 -> 하위 레벨 강등
        sys.running_idx = -1;
    }
}

// ============================================================================
// 9. 메인 함수
// ============================================================================
int main(void) {
    srand((unsigned int)time(NULL));
    memset(&sys, 0, sizeof(SystemKernel));
    sys.running_idx = -1;

    vm_init();
    wait_queue_init();

    // 덤프 파일 오픈 (TP1 명세 준수)
    sys.dump_fd = open("memory_dump.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (sys.dump_fd < 0) { perror("open memory_dump.txt"); exit(EXIT_FAILURE); }

    // System V IPC 메시지 큐 개설
    sys.msqid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    if (sys.msqid < 0) { perror("msgget"); exit(EXIT_FAILURE); }

    // 10개 자식 프로세스 생성 및 페이지 테이블 초기화
    for (int i = 0; i < NUM_CHILDREN; i++) {
        sys.pcb[i].child_idx = i;
        sys.pcb[i].cpu_burst = random_between(3, 9);
        sys.pcb[i].io_burst = random_between(2, 6);
        sys.pcb[i].page_fault_count = 0;
        sys.pcb[i].memory_access_count = 0;

        // 페이지 테이블 Empty 초기화 (Pure Demand Paging)
        for (int p = 0; p < NUM_PAGES_PER_PROC; p++) {
            sys.pcb[i].page_table[p].frame_number = -1;
            sys.pcb[i].page_table[p].valid = false;
            sys.pcb[i].page_table[p].dirty = false;
            sys.pcb[i].page_table[p].last_access_tick = 0;
        }

        pid_t pid = fork();
        if (pid < 0) { perror("fork"); exit(EXIT_FAILURE); }
        if (pid == 0) {
            child_process_routine(sys.msqid, i);
        } else {
            sys.pcb[i].pid = pid;
            ready_enqueue_high(i);
        }
    }

    // 1ms 시그널 인터벌 타이머 등록
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = timer_handler;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGALRM, &sa, NULL);

    struct itimerval timer;
    timer.it_value.tv_sec = 0; timer.it_value.tv_usec = 1000;
    timer.it_interval.tv_sec = 0; timer.it_interval.tv_usec = 1000;
    setitimer(ITIMER_REAL, &timer, NULL);

    sigset_t mask, oldmask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGALRM);

    printf("============================================================\n");
    printf("   OS Term Project #2: Demand Paging & Swapping 시뮬레이터 시작\n");
    printf("============================================================\n");

    // 10,000 틱 완주 메인 루프
    while (sys.tick_count < MAX_TICKS) {
        sigprocmask(SIG_BLOCK, &mask, &oldmask);
        while (pending_ticks == 0) {
            sigsuspend(&oldmask);
        }
        pending_ticks--;
        sigprocmask(SIG_UNBLOCK, &mask, NULL);

        run_scheduler_tick();
    }

    // 타이머 종료
    timer.it_value.tv_sec = 0; timer.it_value.tv_usec = 0;
    timer.it_interval.tv_sec = 0; timer.it_interval.tv_usec = 0;
    setitimer(ITIMER_REAL, &timer, NULL);

    // 자식 프로세스 정상 종료 유도
    for (int i = 0; i < NUM_CHILDREN; i++) {
        MemAccessMsg msg;
        msg.mtype = (long)sys.pcb[i].pid;
        msg.child_idx = MSG_STOP;
        msgsnd(sys.msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), 0);
    }
    for (int i = 0; i < NUM_CHILDREN; i++) {
        waitpid(sys.pcb[i].pid, NULL, 0);
    }

    // 통계 지표 콘솔 출력
    printf("\n========= 가상 메모리 시뮬레이션 최종 성능 지표 =========\n");
    printf("총 수행 틱 수              : %d Ticks\n", sys.tick_count);
    printf("총 메모리 접근 횟수        : %lu 회\n", sys.total_mem_accesses);
    printf("총 Page Fault 횟수         : %lu 회\n", sys.total_page_faults);
    printf("평균 Page Fault Rate       : %.2f%%\n", 
           ((double)sys.total_page_faults / sys.total_mem_accesses) * 100.0);
    printf("---------------------------------------------------------\n");
    printf("[PID별 Page Fault 통계]\n");
    for (int i = 0; i < NUM_CHILDREN; i++) {
        printf("P%d (PID:%d): Faults %4d / Accesses %5d (Fault Rate: %.2f%%)\n",
               i, (int)sys.pcb[i].pid, sys.pcb[i].page_fault_count,
               sys.pcb[i].memory_access_count,
               ((double)sys.pcb[i].page_fault_count / sys.pcb[i].memory_access_count) * 100.0);
    }
    printf("=========================================================\n");

    // 자원 해제
    close(sys.dump_fd);
    msgctl(sys.msqid, IPC_RMID, NULL);
    return 0;
}
