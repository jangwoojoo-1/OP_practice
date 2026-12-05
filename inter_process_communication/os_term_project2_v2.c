#define _DEFAULT_SOURCE
#include <stdio.h>      // 표준 입출력
#include <stdlib.h>     // 메모리 동적 할당 및 난수 : malloc, free, rand, srand, exit
#include <stdbool.h>    // Boolean 자료형
#include <unistd.h>     // POSIX 시스템 호출 : fork(), getpid() 등
#include <time.h>       // 시간 정보 : time()
#include <errno.h>      // 시스템 오류 확인 : errno
#include <signal.h>     // 시그널 제어 : sigaction, sigprocmask, sigsuspend, SIGALRM
#include <string.h>     // 메모리 및 문자열 처리
#include <fcntl.h>      // 저수준 파일 제어 : open, O_WRONLY, O_CREAT, O_TRUNC 등

#include <sys/types.h>  // 기본 시스템 자료형 : pid_t, ssize_t 등
#include <sys/ipc.h>    // IPC 공통 정의 : IPC_CREAT, IPC_PRIVATE, IPC_RMID
#include <sys/msg.h>    // 메시지 큐 : msgget, msgsnd, msgrcv, msgctl
#include <sys/wait.h>   // 프로세스 동기화 및 자원 회수 : waitpid
#include <sys/time.h>   // 시간 및 타이머 : setitimer, struct itimerval


// 1. 시스템 파라미터 및 상수 정의
#define NUM_CHILDREN        10       // 생성할 자식 프로세스 개수 10개
#define TIME_QUANTUM        3        // RR 타임 퀸텀
#define MAX_TICKS           10000    // 총 시뮬레이션 타임 틱
#define PAGE_SIZE           4096     // 4KB 페이지 크기 (Offset: 하위 12비트, 0~4095)
#define NUM_PAGES_PER_PROC  16       // 프로세스당 가상 페이지 수: 16개 (Page #0 ~ #15)
#define NUM_PHYSICAL_FRAMES 32       // 전체 물리 프레임 수: 32개 (총 가상페이지 160개 > 물리 32개로 Swapping 유도)
#define REQ_PAGES_PER_TICK  10       // 틱당 사용자 프로세스가 요청하는 가상 메모리 접근 수: 10개

#define MIN_CPU_BURST       3        // 프로세스 CPU 버스트 최소 틱
#define MAX_CPU_BURST       9        // 프로세스 CPU 버스트 최대 틱
#define MIN_IO_BURST        2        // 프로세스 I/O 대기 최소 틱
#define MAX_IO_BURST        6        // 프로세스 I/O 대기 최대 틱
#define AGING_THRESHOLD     10       // 에이징 발생 대기 시간

#define MSG_STOP            -1       // 자식 프로세스 종료 메시지
#define DUMP_BUF_SIZE       16384    // 덤프 파일 1회 기록 시 사용할 버퍼 크기 (오버플로우 방지용 16KB)


// 2. 가상 메모리 및 주소 변환 자료구조 정의 (Paging & Demand Paging)

// [페이지 테이블 엔트리 구조체: PageTableEntry]
// - 프로세스마다 소유하는 16개 가상 페이지의 매핑 및 상태를 저장
typedef struct {
    int frame_number;                // 매핑된 물리 프레임 번호 (0 ~ NUM_PHYSICAL_FRAMES - 1, 미매핑 시 -1)
    bool valid;                      // 유효 비트 (Valid=1: 물리 메모리 적재 / Invalid=0: 부재, Page Fault 발생)
    bool dirty;                      // 수정 비트 (Dirty=1: Write 발생 -> 희생 시 스왑 영역 저장 필요)
    bool cow;                        // Copy-on-Write 비트 (Option 1 추가 크레딧: 쓰기 시 복제 분기 플래그)
    unsigned long last_access_sequence; // LRU 카운터 (메모리 접근마다 1씩 증가하는 전역 순번 저장)
} PageTableEntry;

// [물리 프레임 정보 구조체: FrameInfo]
// - 물리 메모리의 32개 프레임이 현재 누구에게 할당되어 있는지 역추적
typedef struct {
    int allocated_pid_idx;           // 프레임을 점유 중인 프로세스 인덱스 (0~9, 빈 프레임이면 -1)
    int page_number;                 // 점유 중인 해당 프로세스의 가상 페이지 번호 (0~15, 빈 프레임이면 -1)
    int ref_count;                   // 물리 프레임 공유 참조 카운트 (COW 지원용)
} FrameInfo;

// [자유 프레임 리스트 노드: FreeFrameNode]
// - 단일 연결 리스트(Singly Linked List) 형태로 가용 프레임 풀 관리
typedef struct FreeFrameNode {
    int frame_number;                // 가용 물리 프레임 번호
    struct FreeFrameNode *next;      // 다음 가용 프레임 노드 포인터
} FreeFrameNode;

typedef struct {
    FreeFrameNode *head;             // 리스트의 맨 앞 노드 (할당 시 O(1) Pop)
    int count;                       // 현재 남아있는 자유 프레임 총 개수
} FreeFrameList;

// [IPC 메모리 접근 요청 메시지 구조체: MemAccessMsg]
// - 자식 프로세스가 타임 슬라이스를 받아 발생시킨 10개의 가상 메모리 접근 요청 전달
typedef struct {
    long mtype;                      // 수신 타깃 식별자 (자식 실행 시: PID, 부모 회신 시: child_idx + 1)
    int child_idx;                   // 요청을 보낸 자식 프로세스 인덱스 (0 ~ 9)
    unsigned int va[REQ_PAGES_PER_TICK]; // 자식 프로세스가 생성한 32-bit 가상 주소(VA) 10개
    int is_write[REQ_PAGES_PER_TICK];    // 읽기/쓰기 플래그 (0: READ, 1: WRITE)
    unsigned char write_val[REQ_PAGES_PER_TICK]; // 쓰기(WRITE) 시 메모리에 저장할 1바이트 데이터 값
    int cpu_burst_remaining;         // 자식 프로세스가 1 틱 소비 후 부모에게 회신하는 잔여 CPU 버스트
} MemAccessMsg;


// 3. 프로세스 및 스케줄러 자료구조 (Term Project 1 계승)
// 프로세스 현재 상태를 표현하기 위한 열겨형
typedef enum { 
    READY,    // 실행 대기
    RUNNING,  // 실행
    WAITING   // 대기 - I/O 작업 중
} ProcessState;

// 큐 위치 표현하기 위한 열거형
typedef enum { 
    QUEUE_NONE, // 어떤 큐에도 들어 있지 않음
    QUEUE_HIGH, // Level 0 BST
    QUEUE_LOW,  // Level 1 링크드 리스트
    QUEUE_WAIT  // I/O Waiting Queue
} QueueLocation;

// [프로세스 제어 블록: PCB]
// - 프로세스의 스케줄링 정보 및 고유의 페이지 테이블 보관
typedef struct {
    // 프로세스 식별 정보
    pid_t pid;      // 자식 프로세스의 pid
    int child_idx;  // PCB 배열에서의 인덱스

    // 프로세스 상태 및 우선순위 정보
    ProcessState state;           // 프로세스 상태
    QueueLocation queue_location; // 현재 큐 위치
    int priority_level;           // 우선순위 레벨

    // CPU Burst 및 I/o Burst 정보 
    int cpu_burst;                   // 현재 실행 주기의 남은 CPU 버스트 시간
    int io_burst;                    // 현재 실행 주기의 남은 I/O 대기 시간
    int remaining_quantum;           // 현재 레벨에서 남은 타임 퀀텀 (최대 3 틱)
    
    // Virtual Memory 서브시스템: 프로세스별 독립된 가상 페이지 테이블 (16개 엔트리)
    PageTableEntry page_table[NUM_PAGES_PER_PROC];
    int page_fault_count;            // 해당 프로세스에서 발생한 총 Page Fault 횟수
    int memory_access_count;         // 해당 프로세스의 총 메모리 접근 횟수
    int completed_cycles;            // [CPU 버스트 -> I/O 대기] 완료 사이클 횟수
} PCB;

// Level 0 큐: AVL Tree
typedef struct AVLNode {
    int process_idx;         // PCB 배열에서 프로세스의 인덱스
    unsigned long sequence;  // READY 큐에 들어온 순서(우선순위대로 들어옴)
    int height;              // 높이

    struct AVLNode *left;    // 왼쪽 자식 노드
    struct AVLNode *right;   // 오른쪽 자식 노드
} AVLNode;

// Level 1 큐: Singly Linked List
typedef struct ListNode {
    int process_idx;       // PCB 배열에서 프로세스의 인덱스
    struct ListNode *next; // 다음 노드
} ListNode;

typedef struct {
    ListNode *head; // OUT 위치
    ListNode *tail; // IN 위치
    int count;      // 노드의 개수
} LowQueue;

// I/O 대기 큐: Circular Array 구조
typedef struct {
    int data[NUM_CHILDREN];     // I/O 대기 프로세스 인덱스 배열
    int front;                  // OUT 위치
    int rear;                   // IN 위치
    int count;                  // 개수
} WaitQueue;


// [전체 커널 시뮬레이터 통합 제어 구조체: SystemKernel]
typedef struct {
    int msqid;                       // System V 메시지 큐 식별자
    int dump_fd;                     // memory_dump.txt 저수준 파일 디스크립터
    int tick_count;                  // 현재 시뮬레이션 틱 (Tick 0 ~ 9999)
    int running_idx;                 // CPU를 점유 중인 실행 프로세스 인덱스 (-1: IDLE)
    PCB pcb[NUM_CHILDREN];           // 10개 프로세스 PCB 배열
    
    // CPU 스케줄러 다단계 피드백 큐 (MLFQ)
    AVLNode *high_root;              // Level 0 AVL Tree 루트 포인터
    LowQueue low_queue;              // Level 1 Linked List 큐
    WaitQueue wait_queue;            // I/O 원형 대기 큐
    unsigned long enqueue_sequence;  // 큐 진입 순서 발급 카운터
    
    // 소프트웨어 MMU (Memory Management Unit) 및 메모리 계층
    PageTableEntry *mmu_ptbr;        // Page Table Base Register: 현재 실행 프로세스의 페이지 테이블 주소 포인터
    FreeFrameList free_frame_list;   // 빈 물리 프레임 관리 단일 연결 리스트
    FrameInfo frames[NUM_PHYSICAL_FRAMES]; // 물리 프레임 역참조 테이블 (Frame -> PID/Page)
    unsigned char physical_memory[NUM_PHYSICAL_FRAMES][PAGE_SIZE]; // 시뮬레이션 물리 RAM 공간 (32개 x 4KB)
    unsigned char swap_space[NUM_CHILDREN][NUM_PAGES_PER_PROC][PAGE_SIZE]; // 프로세스별 스왑 디스크 백킹 스토어
    bool swap_valid[NUM_CHILDREN][NUM_PAGES_PER_PROC]; // 스왑 영역 내 유효한 사본 존재 여부 플래그
    unsigned long memory_access_sequence; // 메모리 접근마다 1씩 증가하는 전역 LRU 시퀀스 카운터
    
    // 종합 성능 측정 지표
    unsigned long total_page_faults; // 총 Page Fault 발생 횟수
    unsigned long total_mem_accesses;// 총 메모리 접근 횟수 (10,000 틱 x 10회 = 100,000회)
    unsigned long total_clean_swaps; // 디스크 쓰기를 생략한 Clean 페이지 교체 횟수 (Discard)
    unsigned long total_dirty_swaps; // 디스크 스왑 쓰기를 수행한 Dirty 페이지 교체 횟수 (Disk Write)
    unsigned long total_cow_faults;  // Copy-on-Write 분기 횟수
    int total_dispatches;            // 스케줄러 디스패치 총 횟수
    int total_context_switches;      // 문맥 교환 총 횟수
} SystemKernel;

// 커널
static SystemKernel sys;
// SIGALRM으로 발생한 타이머 이벤트를 기록하는 변수
// volatile : 컴파일러가 임의로 값을 캐싱하지 않도록 함
// sig_atomic_t : 시그널 처리와 관련해 원자적으로 접근할 수 있도록 사용하는 자료형
static volatile sig_atomic_t pending_ticks = 0;


// 4. 저수준 파일 입출력 및 유틸리티

// [write_all: 저수준 원자적 파일 기록 함수]
// - write() 호출 시 시그널 인터럽트(EINTR)나 부분 쓰기가 발생해도 요청한 전체 바이트를 누락 없이 파일에 기록
static bool write_all(int fd, const char *buf, size_t len) {
    size_t written = 0;
    while (written < len) {
        ssize_t ret = write(fd, buf + written, len - written);
        if (ret < 0) {
            if (errno == EINTR) continue; // 시그널 인터럽트 발생 시 재시도
            return false;
        }
        if (ret == 0) return false;
        written += (size_t)ret;
    }
    return true;
}

// [random_between: 지정 범위 [min, max] 균등 난수 생성]
static int random_between(int min, int max) {
    return min + rand() % (max - min + 1);
}


// 5. 자유 프레임 리스트 (Free Page Frame List) 모듈

// [free_list_init: 자유 프레임 리스트 초기화]
// - 0번부터 31번까지 32개의 물리 프레임을 역순으로 삽입하여 0번 프레임이 head가 되도록 연결
static void free_list_init(void) {
    sys.free_frame_list.head = NULL;
    sys.free_frame_list.count = 0;
    for (int f = NUM_PHYSICAL_FRAMES - 1; f >= 0; f--) {
        FreeFrameNode *node = (FreeFrameNode *)malloc(sizeof(FreeFrameNode));
        if (!node) { perror("malloc FreeFrameNode"); exit(EXIT_FAILURE); }
        node->frame_number = f;
        node->next = sys.free_frame_list.head;
        sys.free_frame_list.head = node;
        sys.free_frame_list.count++;
    }
}

// [free_list_allocate: 가용 프레임 1개 할당 (O(1))]
// - 리스트의 맨 앞 노드를 꺼내어 프레임 번호를 반환하고 노드 메모리 해제
static int free_list_allocate(void) {
    if (!sys.free_frame_list.head) return -1; // 빈 프레임 고갈
    FreeFrameNode *node = sys.free_frame_list.head;
    int frame = node->frame_number;
    sys.free_frame_list.head = node->next;
    sys.free_frame_list.count--;
    free(node);
    return frame;
}

// [free_list_free: 프레임 반환 (O(1))]
// - 회수된 프레임을 리스트 맨 앞에 다시 삽입
static void free_list_free(int frame) {
    FreeFrameNode *node = (FreeFrameNode *)malloc(sizeof(FreeFrameNode));
    if (!node) { perror("malloc FreeFrameNode"); exit(EXIT_FAILURE); }
    node->frame_number = frame;
    node->next = sys.free_frame_list.head;
    sys.free_frame_list.head = node;
    sys.free_frame_list.count++;
}

// [vm_reclaim_process_frames: 프로세스 종료 시 점유 자원 완전 회수]
// - 프로세스가 점유했던 모든 유효 프레임을 Free Frame List로 안전하게 반환
static void vm_reclaim_process_frames(int p_idx) {
    for (int p = 0; p < NUM_PAGES_PER_PROC; p++) {
        PageTableEntry *pte = &sys.pcb[p_idx].page_table[p];
        if (pte->valid && pte->frame_number >= 0) {
            int frame = pte->frame_number;
            sys.frames[frame].ref_count--;
            if (sys.frames[frame].ref_count <= 0) {
                sys.frames[frame].allocated_pid_idx = -1;
                sys.frames[frame].page_number = -1;
                free_list_free(frame); // 가용 프레임 풀에 반환
            }
            pte->valid = false;
            pte->frame_number = -1;
            pte->dirty = false;
            pte->cow = false;
        }
        sys.swap_valid[p_idx][p] = false;
    }
}


// 6. 가상 메모리 관리 및 LRU Swapping 모듈 (Option 1)

// [vm_init: 가상 메모리 서브시스템 전체 초기화]
static void vm_init(void) {
    free_list_init();
    memset(sys.frames, 0, sizeof(sys.frames));
    memset(sys.physical_memory, 0, sizeof(sys.physical_memory));
    for (int i = 0; i < NUM_PHYSICAL_FRAMES; i++) {
        sys.frames[i].allocated_pid_idx = -1;
        sys.frames[i].page_number = -1;
        sys.frames[i].ref_count = 0;
    }
    sys.mmu_ptbr = NULL;
    sys.total_page_faults = 0;
    sys.total_mem_accesses = 0;
    sys.total_clean_swaps = 0;
    sys.total_dirty_swaps = 0;
    sys.total_cow_faults = 0;
    sys.memory_access_sequence = 0;
    memset(sys.swap_space, 0, sizeof(sys.swap_space));
    memset(sys.swap_valid, 0, sizeof(sys.swap_valid));
}

// [vm_find_lru_victim: 카운터 기반 엄밀한 LRU 희생자(Victim) 프레임 탐색]
// - 전체 32개 물리 프레임을 전수 검사하여 last_access_sequence가 가장 작은 프레임 선정
static int vm_find_lru_victim(void) {
    unsigned long oldest_sequence = ~0UL; // 최댓값 초기화
    int victim_frame = -1;

    for (int f = 0; f < NUM_PHYSICAL_FRAMES; f++) {
        int p_idx = sys.frames[f].allocated_pid_idx;
        int page_num = sys.frames[f].page_number;
        if (p_idx >= 0 && p_idx < NUM_CHILDREN &&
            page_num >= 0 && page_num < NUM_PAGES_PER_PROC) {
            unsigned long seq = sys.pcb[p_idx].page_table[page_num].last_access_sequence;
            if (seq < oldest_sequence) {
                oldest_sequence = seq;
                victim_frame = f; // 가장 오랫동안 참조되지 않은 프레임 갱신
            }
        }
    }
    return victim_frame;
}

// [vm_handle_memory_access: MMU 주소 변환 및 요구 페이징 핸들러]
// - 4KB 페이징 주소 분해: VA = (p << 12) | d
// - Valid bit 확인 -> Page Fault 처리 (Free Frame 할당 or LRU 교체)
// - Dirty bit 검사 -> 스왑 영역 백업(Disk Write) or 단순 폐기(Discard)
// - 실제 RAM 입출력 및 물리 주소(PA) 계산
static void vm_handle_memory_access(int p_idx, unsigned int va, bool is_write,
                                    unsigned char write_val, char *log_out, size_t log_size) {
    sys.total_mem_accesses++;
    sys.pcb[p_idx].memory_access_count++;

    // 1. 가상 주소 분해: 상위 비트 = 가상 페이지 번호(p), 하위 12비트 = 오프셋(d)
    int virt_page = (int)((va >> 12) & 0xF); // Page 0 ~ 15
    int offset = (int)(va & 0xFFF);           // Offset 0 ~ 4095 (4KB)
    
    // MMU PTBR 레지스터를 통해 현재 프로세스의 페이지 테이블 엔트리(PTE) 참조
    PageTableEntry *pte = &sys.mmu_ptbr[virt_page];

    int assigned_frame = -1;
    char fault_event[192] = "HIT";
    char pt_change[192] = "No Change";
    unsigned char accessed_val = 0;

    // 2. 유효 비트(Valid-Invalid bit) 검사
    if (!pte->valid) {
        // [PAGE FAULT 트랩 발생]
        sys.total_page_faults++;
        sys.pcb[p_idx].page_fault_count++;

        // Case A: 가용 물리 프레임이 존재하는 경우
        if (sys.free_frame_list.count > 0) {
            assigned_frame = free_list_allocate();
            
            // 이전에 스왑 영역으로 쫓겨난 적이 있는 페이지인지 확인 (Swap-In 복원)
            if (sys.swap_valid[p_idx][virt_page]) {
                memcpy(sys.physical_memory[assigned_frame],
                       sys.swap_space[p_idx][virt_page], PAGE_SIZE);
                snprintf(fault_event, sizeof(fault_event),
                         "PAGE-FAULT(Swap-in: P%d:Page%d -> Frame %d)",
                         p_idx, virt_page, assigned_frame);
            } else {
                // 최초 접근 페이지: 0으로 초기화 (Zero-fill on Demand)
                memset(sys.physical_memory[assigned_frame], 0, PAGE_SIZE);
                snprintf(fault_event, sizeof(fault_event),
                         "PAGE-FAULT(Zero-fill: Frame %d)", assigned_frame);
            }
            
            snprintf(pt_change, sizeof(pt_change),
                     "PTE[P%d:Page%d] Valid:0->1, Frame:-1->%d",
                     p_idx, virt_page, assigned_frame);
                     
            pte->frame_number = assigned_frame;
            pte->valid = true;
            pte->dirty = false;
            pte->cow = false;
            sys.frames[assigned_frame].allocated_pid_idx = p_idx;
            sys.frames[assigned_frame].page_number = virt_page;
            sys.frames[assigned_frame].ref_count = 1;
        } 
        // Case B: 물리 메모리 고갈 (32개 프레임 전실) -> LRU Swapping 모듈 가동
        else {
            int victim_frame = vm_find_lru_victim();
            if (victim_frame < 0) {
                snprintf(log_out, log_size,
                         "    [VA:0x%05X] PAGE-FAULT ERROR: no available victim frame\n", va);
                return;
            }

            int victim_pid = sys.frames[victim_frame].allocated_pid_idx;
            int victim_page = sys.frames[victim_frame].page_number;
            PageTableEntry *victim_pte = &sys.pcb[victim_pid].page_table[victim_page];
            bool was_dirty = victim_pte->dirty;

            // 12-13강 이론: Dirty-bit 검사를 통한 디스크 I/O 최적화
            if (was_dirty) {
                // 수정된 페이지: 백킹 스토어(Swap 공간)로 실제 데이터 저장 (Disk Write 발생)
                memcpy(sys.swap_space[victim_pid][victim_page],
                       sys.physical_memory[victim_frame], PAGE_SIZE);
                sys.swap_valid[victim_pid][victim_page] = true;
                sys.total_dirty_swaps++;
                snprintf(fault_event, sizeof(fault_event),
                         "PAGE-FAULT(LRU Swap: P%d:Page%d DIRTY->Swap, Frame %d)",
                         victim_pid, victim_page, victim_frame);
            } else {
                // 미수정(Clean) 페이지: 스왑 저장 생략, 단순 폐기(Discard)로 I/O 시간 단축
                sys.total_clean_swaps++;
                snprintf(fault_event, sizeof(fault_event),
                         "PAGE-FAULT(LRU Swap: P%d:Page%d CLEAN->Discard, Frame %d)",
                         victim_pid, victim_page, victim_frame);
            }

            // 희생자(Victim) 페이지 테이블 엔트리 무효화 (Swap-Out 완료)
            victim_pte->valid = false;
            victim_pte->frame_number = -1;
            victim_pte->dirty = false;
            victim_pte->cow = false;

            // 새 페이지 적재 (Swap-In 복원 또는 Zero-fill)
            if (sys.swap_valid[p_idx][virt_page]) {
                memcpy(sys.physical_memory[victim_frame],
                       sys.swap_space[p_idx][virt_page], PAGE_SIZE);
                strncat(fault_event, " | Swap-in", sizeof(fault_event) - strlen(fault_event) - 1);
            } else {
                memset(sys.physical_memory[victim_frame], 0, PAGE_SIZE);
                strncat(fault_event, " | Zero-fill", sizeof(fault_event) - strlen(fault_event) - 1);
            }

            snprintf(pt_change, sizeof(pt_change),
                     "PTE[P%d:P%d] V:1->0,F:%d->-1 | PTE[P%d:P%d] V:0->1,F:-1->%d",
                     victim_pid, victim_page, victim_frame,
                     p_idx, virt_page, victim_frame);

            assigned_frame = victim_frame;
            pte->frame_number = assigned_frame;
            pte->valid = true;
            pte->dirty = false;
            pte->cow = false;
            sys.frames[assigned_frame].allocated_pid_idx = p_idx;
            sys.frames[assigned_frame].page_number = virt_page;
            sys.frames[assigned_frame].ref_count = 1;
        }
    } else {
        // [HIT]: 이미 물리 메모리에 상주하므로 프레임 번호 즉시 획득
        assigned_frame = pte->frame_number;
    }

    // 3. LRU 순번 갱신: 메모리 접근이 일어날 때마다 단조 증가 시퀀스 번호 기록
    pte->last_access_sequence = ++sys.memory_access_sequence;

    // 4. 실제 물리 RAM 입출력 수행
    if (is_write) {
        pte->dirty = true; // 쓰기 작업 발생 시 Dirty bit 설정
        sys.physical_memory[assigned_frame][offset] = write_val;
        accessed_val = write_val;
    } else {
        accessed_val = sys.physical_memory[assigned_frame][offset];
    }

    // 5. 물리 주소 합성: PA = (Frame# << 12) | Offset
    unsigned int pa = ((unsigned int)assigned_frame << 12) | (unsigned int)offset;

    // 6. 덤프 로그 포맷 생성 (VA, PA, P/F/D, READ/WRITE Val, Fault 이벤트, PT 변화)
    snprintf(log_out, log_size,
             "    [VA:0x%05X -> PA:0x%05X] (Page:%2d, Frame:%2d, Offset:0x%03X) %s Val:0x%02X | Event: %s | PT: %s\n",
             va, pa, virt_page, assigned_frame, offset,
             is_write ? "WRITE" : "READ ", accessed_val, fault_event, pt_change);
}


// 7. 스케줄러 큐 관리 함수 (AVL Tree / Linked List / Wait Queue - TP1 계승)

// 높이 계산 : 전달받은 노드의 높이를 반환
static int avl_height(AVLNode *node) {
    return node ? node->height : 0;
}

// 더 큰 값 반환
static int max_int(int a, int b) {
    return (a > b) ? a : b;
}

// 높이 갱신 : 왼쪽과 오른쪽 서브트리 중 더 높은 쪽을 기준으로 계산
static void avl_update_height(AVLNode *node) {
    if (node)
        node->height = 1 + max_int(avl_height(node->left), avl_height(node->right));
}

// Balance Factor 계산 : 균형 상태 확인을 위해
static int avl_balance_factor(AVLNode *node) {
    return node ? avl_height(node->left) - avl_height(node->right) : 0;
}

// R 회전
static AVLNode *avl_rotate_right(AVLNode *y) {
    AVLNode *x = y->left;
    AVLNode *t2 = x->right;
    x->right = y;
    y->left = t2;
    avl_update_height(y);
    avl_update_height(x);
    return x;
}

// L 회전
static AVLNode *avl_rotate_left(AVLNode *x) {
    AVLNode *y = x->right;
    AVLNode *t2 = y->left;
    y->left = x;
    x->right = t2;
    avl_update_height(x);
    avl_update_height(y);
    return y;
}

 // AVL 트리 노드 삽입(순서에 따라 정렬)
static AVLNode *avl_insert(AVLNode *node, int process_idx, unsigned long seq) {
    // AVL 트리가 없다면
    if (!node) {
        AVLNode *n = (AVLNode *)malloc(sizeof(AVLNode));
        
        // 노드 초기 값 입력
        n->process_idx = process_idx; 
        n->sequence = seq;
        n->height = 1; 
        n->left = NULL;
        n->right = NULL;
        return n;
    }

    // 삽입할 위치 탐색
    if (seq < node->sequence) node->left = avl_insert(node->left, process_idx, seq);
    else node->right = avl_insert(node->right, process_idx, seq);

    // 높이 갱신 및 균형 확인
    avl_update_height(node);
    int bf = avl_balance_factor(node);
    
    // LL
    if (bf > 1 && seq < node->left->sequence) return avl_rotate_right(node);
    // RR
    if (bf < -1 && seq > node->right->sequence) return avl_rotate_left(node);
    //LR
    if (bf > 1 && seq > node->left->sequence) {
        node->left = avl_rotate_left(node->left); 
        return avl_rotate_right(node);
    }
    // RL
    if (bf < -1 && seq < node->right->sequence) {
        node->right = avl_rotate_right(node->right); 
        return avl_rotate_left(node);
    }
    return node;
}

// AVL 트리에서 가장 작은 값 삭제 ( 우선순위 1위 삭제 )
static AVLNode *avl_delete_min(AVLNode *node, int *out_process_idx) {
    if (!node) return NULL;
    // 루트가 제일 작을 경우
    if (!node->left) {
        *out_process_idx = node->process_idx;
        AVLNode *r = node->right; 
        free(node); 
        return r;
    }
    // 왼쪽으로 이동해서 가장 작은 값 찾기
    node->left = avl_delete_min(node->left, out_process_idx);
    // 삭제 후 높이 갱신 및 균형 확인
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
    sys.low_queue.count++;
}

static int low_dequeue(void) {
    if (!sys.low_queue.head) return -1;
    ListNode *n = sys.low_queue.head;
    int idx = n->process_idx;
    sys.low_queue.head = n->next;
    if (!sys.low_queue.head) sys.low_queue.tail = NULL;
    sys.low_queue.count--;
    free(n);
    return idx;
}

static void wait_queue_init(void) { 
  sys.wait_queue.front = sys.wait_queue.rear = sys.wait_queue.count = 0; 
}

static void wait_enqueue(int p_idx) {
    if (sys.wait_queue.count >= NUM_CHILDREN) return;
    sys.pcb[p_idx].state = WAITING;
    sys.pcb[p_idx].queue_location = QUEUE_WAIT;
    sys.wait_queue.data[sys.wait_queue.rear] = p_idx;
    sys.wait_queue.rear = (sys.wait_queue.rear + 1) % NUM_CHILDREN;
    sys.wait_queue.count++;
}


// 8. 사용자 프로세스 루틴 (User Process: 틱당 10개 가상 주소 및 R/W 요청 생성)
static void child_process_routine(int msqid, int my_idx) {
    srand((unsigned int)(time(NULL) ^ (getpid() << 16)));
    pid_t my_pid = getpid();
    MemAccessMsg msg;

    while (1) {
        // 부모 커널로부터 실행 틱 신호 수신 대기 (블로킹 대기)
        if (msgrcv(msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), (long)my_pid, 0) < 0) {
            if (errno == EINTR) continue;
            break;
        }

        // 시뮬레이션 종료 여부 확인
        if (msg.child_idx == MSG_STOP) {
            _exit(EXIT_SUCCESS);
        }

        // 1 틱 소비 및 자식 자신의 CPU 버스트 차감 반영
        if (msg.cpu_burst_remaining > 0) msg.cpu_burst_remaining--;

        // 10개 가상 주소(VA) 생성 (80% 확률로 Page 0~3 국소 영역 집중 참조 - Locality of Reference)
        for (int i = 0; i < REQ_PAGES_PER_TICK; i++) {
            int page;
            if (rand() % 100 < 80) {
                page = random_between(0, 3); // Hot working set (국소 지역)
            } else {
                page = random_between(4, NUM_PAGES_PER_PROC - 1); // Cold set (산발 참조)
            }
            int offset = random_between(0, PAGE_SIZE - 1);
            
            // 32-bit 가상 주소 합성: (Page# << 12) | Offset
            msg.va[i] = ((unsigned int)page << 12) | (unsigned int)offset;
            msg.is_write[i] = (rand() % 100 < 30) ? 1 : 0; // 30% 확률로 Write
            msg.write_val[i] = (unsigned char)(rand() % 256); // 기록할 임의의 1바이트 값
        }

        // 자식별 고유 회신 mtype을 지정하여 메시지 혼선 원천 방지
        msg.mtype = (long)my_idx + 1;
        msg.child_idx = my_idx;
        while (msgsnd(msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), 0) < 0) {
            if (errno == EINTR) continue;
            break;
        }
    }
    _exit(EXIT_SUCCESS);
}


// 9. 시뮬레이션 틱 및 MMU 스케줄링 파이프라인

 // Time Handler : SIGALRM 시그널 발생 시 실행
static void timer_handler(int sig) { 
    // 컴파일러의 unused parameter 경고 방지를 위해
    (void)sig; 
    // 타이머 발생마다 대기 중인 Tick의 개수 증가시킴
    pending_ticks++; 
}

static void run_scheduler_tick(void) {
    sys.tick_count++; // 첫 실행 시 Tick 0으로 시작
    char dump_buf[DUMP_BUF_SIZE];
    int buf_offset = 0;

    // (1) I/O 대기 큐 갱신
    int io_count = sys.wait_queue.count;
    for (int i = 0; i < io_count; i++) {
        int p_idx = sys.wait_queue.data[sys.wait_queue.front];
        sys.wait_queue.front = (sys.wait_queue.front + 1) % NUM_CHILDREN;
        sys.wait_queue.count--;

        sys.pcb[p_idx].io_burst--;
        if (sys.pcb[p_idx].io_burst <= 0) {
            sys.pcb[p_idx].completed_cycles++;
            sys.pcb[p_idx].cpu_burst = random_between(MIN_CPU_BURST, MAX_CPU_BURST);
            sys.pcb[p_idx].io_burst = random_between(MIN_IO_BURST, MAX_IO_BURST);
            ready_enqueue_high(p_idx);
        } else {
            sys.wait_queue.data[sys.wait_queue.rear] = p_idx;
            sys.wait_queue.rear = (sys.wait_queue.rear + 1) % NUM_CHILDREN;
            sys.wait_queue.count++;
        }
    }

    // (2) 디스패치: Level 0 우선, 비어 있으면 Level 1
    if (sys.running_idx < 0) {
        if (sys.high_root) {
            sys.high_root = avl_delete_min(sys.high_root, &sys.running_idx);
            sys.total_dispatches++;
            sys.total_context_switches++;
        } else if (sys.low_queue.head) {
            sys.running_idx = low_dequeue();
            sys.total_dispatches++;
            sys.total_context_switches++;
        }
    }

    // CPU 유휴(IDLE) 상태 처리
    if (sys.running_idx < 0) {
        buf_offset += snprintf(dump_buf + buf_offset, sizeof(dump_buf) - (size_t)buf_offset,
                               "[Tick %05d] CPU IDLE | ReadyHigh:%s ReadyLow:%d Waiting:%d FreeFrames:%d\n",
                               sys.tick_count, sys.high_root ? "NONEMPTY" : "EMPTY",
                               sys.low_queue.count, sys.wait_queue.count,
                               sys.free_frame_list.count);
        if (!write_all(sys.dump_fd, dump_buf, (size_t)buf_offset)) {
            perror("write memory_dump.txt");
        }
        return;
    }

    int cur_idx = sys.running_idx;
    PCB *cur_proc = &sys.pcb[cur_idx];
    cur_proc->state = RUNNING;
    
    // [MMU 컨텍스트 복원: PTBR 갱신]
    sys.mmu_ptbr = cur_proc->page_table;

    // (3) 자식에게 실행 틱 권한 부여 및 버스트 정보 전달
    MemAccessMsg msg;
    memset(&msg, 0, sizeof(msg));
    msg.mtype = (long)cur_proc->pid;
    msg.child_idx = cur_idx;
    msg.cpu_burst_remaining = cur_proc->cpu_burst;
    if (msgsnd(sys.msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), 0) < 0) {
        perror("msgsnd dispatch");
        return;
    }

    // 자식의 10개 메모리 접근 요청 수신
    ssize_t received;
    do {
        received = msgrcv(sys.msqid, &msg, sizeof(MemAccessMsg) - sizeof(long),
                          (long)cur_idx + 1, 0);
    } while (received < 0 && errno == EINTR);
    if (received < 0) {
        perror("msgrcv memory request");
        return;
    }
    cur_proc->cpu_burst = msg.cpu_burst_remaining;

    // 덤프 헤더 작성
    buf_offset += snprintf(dump_buf + buf_offset, sizeof(dump_buf) - (size_t)buf_offset,
                           "[Tick %05d] Process P%d (PID:%d) Scheduled | Rem Quantum:%d, Rem Burst:%d | FreeFrames:%d\n",
                           sys.tick_count, cur_idx, (int)cur_proc->pid,
                           cur_proc->remaining_quantum - 1, cur_proc->cpu_burst,
                           sys.free_frame_list.count);

    // (4) MMU 주소 변환 및 요구 페이징 10회 루프
    for (int req = 0; req < REQ_PAGES_PER_TICK; req++) {
        char mem_log[512];
        vm_handle_memory_access(cur_idx, msg.va[req], msg.is_write[req] == 1,
                                msg.write_val[req], mem_log, sizeof(mem_log));
        int remaining = (int)sizeof(dump_buf) - buf_offset;
        if (remaining > 1) {
            int added = snprintf(dump_buf + buf_offset, (size_t)remaining, "%s", mem_log);
            if (added > 0) buf_offset += (added < remaining) ? added : remaining - 1;
        }
    }

    // 저수준 시스템 콜 write()로 원자적 파일 기록
    if (!write_all(sys.dump_fd, dump_buf, (size_t)buf_offset)) {
        perror("write memory_dump.txt");
    }

    // (5) 타임 퀀텀 차감 및 큐 전이
    cur_proc->remaining_quantum--;
    if (cur_proc->cpu_burst <= 0) {
        wait_enqueue(cur_idx);
        sys.running_idx = -1;
    } else if (cur_proc->remaining_quantum <= 0) {
        low_enqueue(cur_idx); // 퀀텀 소진 -> Level 1 강등
        sys.running_idx = -1;
    }
}


// 10. 메인 함수
int main(void) {
    srand((unsigned int)time(NULL));
    memset(&sys, 0, sizeof(SystemKernel));
    sys.running_idx = -1;
    sys.tick_count = -1; // run_scheduler_tick() 첫 호출 시 0번 틱으로 시작

    vm_init();
    wait_queue_init();

    // 저수준 시스템 콜 open()으로 memory_dump.txt 생성 (0644 권한)
    sys.dump_fd = open("schedule_dump.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (sys.dump_fd < 0) { perror("open schedule_dump.txt"); exit(EXIT_FAILURE); }

    // System V 메시지 큐 개설
    sys.msqid = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
    if (sys.msqid < 0) { perror("msgget"); exit(EXIT_FAILURE); }

    // 10개 자식 프로세스 생성 및 페이지 테이블 Empty 초기화
    for (int i = 0; i < NUM_CHILDREN; i++) {
        sys.pcb[i].child_idx = i;
        sys.pcb[i].cpu_burst = random_between(MIN_CPU_BURST, MAX_CPU_BURST);
        sys.pcb[i].io_burst = random_between(MIN_IO_BURST, MAX_IO_BURST);
        sys.pcb[i].page_fault_count = 0;
        sys.pcb[i].memory_access_count = 0;
        sys.pcb[i].completed_cycles = 0;

        // Pure Demand Paging: 초기에는 모든 엔트리를 Invalid(-1)로 설정
        for (int p = 0; p < NUM_PAGES_PER_PROC; p++) {
            sys.pcb[i].page_table[p].frame_number = -1;
            sys.pcb[i].page_table[p].valid = false;
            sys.pcb[i].page_table[p].dirty = false;
            sys.pcb[i].page_table[p].cow = false;
            sys.pcb[i].page_table[p].last_access_sequence = 0;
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

    // 1ms 고정밀 시그널 인터벌 타이머(ITIMER_REAL) 설정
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

    printf("========================================================================\n");
    printf("   OS Term Project #2: Virtual Memory (Demand Paging & LRU Swapping)\n");
    printf("========================================================================\n");

    // 10,000 틱 완주 메인 루프 (Tick 0 ~ 9999)
    while (sys.tick_count < MAX_TICKS - 1) {
        sigprocmask(SIG_BLOCK, &mask, &oldmask);
        while (pending_ticks == 0) {
            sigsuspend(&oldmask); // 시그널 인터럽트 대기
        }
        pending_ticks--;
        sigprocmask(SIG_UNBLOCK, &mask, NULL);

        run_scheduler_tick();
    }

    // 타이머 종료
    timer.it_value.tv_sec = 0; timer.it_value.tv_usec = 0;
    timer.it_interval.tv_sec = 0; timer.it_interval.tv_usec = 0;
    setitimer(ITIMER_REAL, &timer, NULL);

    // 자식 프로세스 정상 종료 신호 전달
    for (int i = 0; i < NUM_CHILDREN; i++) {
        MemAccessMsg msg;
        msg.mtype = (long)sys.pcb[i].pid;
        msg.child_idx = MSG_STOP;
        msgsnd(sys.msqid, &msg, sizeof(MemAccessMsg) - sizeof(long), 0);
    }
    // 좀비 프로세스 방지: 모든 자식의 종료 상태 회수
    for (int i = 0; i < NUM_CHILDREN; i++) {
        waitpid(sys.pcb[i].pid, NULL, 0);
    }

    // 프로세스 점유 프레임 100% 회수 검증
    for (int i = 0; i < NUM_CHILDREN; i++) {
        vm_reclaim_process_frames(i);
    }

    // 최종 성능 지표 콘솔 출력
    printf("\n========= 가상 메모리 시뮬레이션 최종 성능 지표 (10,000 Ticks) =========\n");
    printf("총 수행 틱 수              : %d Ticks (Tick 0 ~ %d)\n", sys.tick_count + 1, sys.tick_count);
    printf("총 가상 메모리 접근 횟수   : %lu 회\n", sys.total_mem_accesses);
    printf("총 Page Fault 횟수         : %lu 회\n", sys.total_page_faults);
    printf("평균 Page Fault Rate       : %.2f%%\n",
           sys.total_mem_accesses ? ((double)sys.total_page_faults / sys.total_mem_accesses) * 100.0 : 0.0);
    printf("평균 Hit Rate              : %.2f%%\n",
           sys.total_mem_accesses ? (1.0 - ((double)sys.total_page_faults / sys.total_mem_accesses)) * 100.0 : 0.0);
    unsigned long total_swaps = sys.total_clean_swaps + sys.total_dirty_swaps;
    printf("Clean Page Swaps (Discard) : %lu 회 (%.2f%%)\n",
           sys.total_clean_swaps, total_swaps ? ((double)sys.total_clean_swaps / total_swaps) * 100.0 : 0.0);
    printf("Dirty Page Swaps (DiskWrite): %lu 회 (%.2f%%)\n",
           sys.total_dirty_swaps, total_swaps ? ((double)sys.total_dirty_swaps / total_swaps) * 100.0 : 0.0);
    printf("Copy-On-Write (COW) Faults : %lu 회\n", sys.total_cow_faults);
    printf("자유 프레임 최종 회수 완료 : %d / %d Frames\n", 
           sys.free_frame_list.count, NUM_PHYSICAL_FRAMES);
    printf("------------------------------------------------------------------------\n");
    printf("[PID별 세부 가상 메모리 성능 통계]\n");
    for (int i = 0; i < NUM_CHILDREN; i++) {
        printf("P%d (PID:%d): Faults %4d / Accesses %5d (Fault Rate: %.2f%%) | Cycles: %d\n",
               i, (int)sys.pcb[i].pid, sys.pcb[i].page_fault_count,
               sys.pcb[i].memory_access_count,
               sys.pcb[i].memory_access_count ? ((double)sys.pcb[i].page_fault_count / sys.pcb[i].memory_access_count) * 100.0 : 0.0,
               sys.pcb[i].completed_cycles);
    }
    printf("========================================================================\n");

    // 자원 해제
    close(sys.dump_fd);
    msgctl(sys.msqid, IPC_RMID, NULL);
    return 0;
}
