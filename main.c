#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

// CONSTANTS
#define NUM_THREADS 4
#define NUM_PRIORITIES 32

// SCheudler wakes up every 5 ms
#define TICK_MS 5
// Set to 1 billion, and the ULL so it not overflow
#define COUNT_TO 1000000000ULL

// Super interesting, don't have to set explicit numbers since each name is the distinct value
enum {
    WAITING = 0,
    READY = 1,
    RUNNING = 2,
    DONE = 3
};

// STRUCT
// Define the List Header Struct
typedef struct {
    LIST_ENTRY entry;
    CRITICAL_SECTION lock;
    ULONG_PTR size;
} LIST_HEAD, * PLIST_HEAD;


typedef struct THREAD_METADATA {
    // Used to put into the ready priorities linked liists
    LIST_ENTRY entry;
    // Actual Windows thread, used to suspend/resume
    HANDLE handle;
    // Inherent priority
    int base_priority;
    // Priority that changes, whether equal to og base or boosted.
    int curr_priority;
    // Keeps track of how long its been running at curr priority
    ULONG64 ticks_at_curr_priority;
    // Keeps track of how long this thread has been waiting
    // Help decide how much to boost it later on
    ULONG64 ticks_waiting;
    // Four states: waiting, ready, running, done.
    int state;
    // Keeps track of funtimes
    LARGE_INTEGER start_time;
} THREAD_METADATA, * PTHREAD_METADATA;

// GLOBALS
HANDLE shutdown_event;
HANDLE schedule_thread;

CRITICAL_SECTION wait_list_lock;

// A ready list with different buckets to represent the different priorities
LIST_HEAD ready_list[NUM_PRIORITIES];

HANDLE threads[NUM_THREADS];
THREAD_METADATA thread_metadata[NUM_THREADS];

// FUNCTION
VOID
InitializeListHead (
    PLIST_ENTRY ListHead
    )
{
    ListHead->Flink = ListHead->Blink = ListHead;
    return;
}

BOOLEAN
IsListEmpty (
    PLIST_ENTRY ListHead
    )
{
    return (BOOLEAN) (ListHead->Flink == ListHead);
}

VOID
InsertTailList (
    PLIST_ENTRY ListHead,
    PLIST_ENTRY Entry
    )
{
    PLIST_ENTRY Blink;

    //
    // Insert a new entry at the tail.
    //

    Blink = ListHead->Blink;

    Entry->Flink = ListHead;
    Entry->Blink = Blink;

    Blink->Flink = Entry;

    ListHead->Blink = Entry;

    return;
}

PLIST_ENTRY
RemoveHeadList (
    PLIST_ENTRY ListHead
    )
{
    PLIST_ENTRY Flink;
    PLIST_ENTRY Entry;

    // Remove the entry currently at the head of the list.
    //

    Entry = ListHead->Flink;
    Flink = Entry->Flink;
    ListHead->Flink = Flink;
    Flink->Blink = ListHead;

    return Entry;
}

BOOLEAN
RemoveEntryList (
    PLIST_ENTRY Entry
    )
{
    PLIST_ENTRY Blink;
    PLIST_ENTRY Flink;

    //
    // Remove the caller's known entry.
    //

    Flink = Entry->Flink;
    Blink = Entry->Blink;
    Blink->Flink = Flink;
    Flink->Blink = Blink;

    //
    // Return whether list is now empty.
    //
    return (BOOLEAN) (Flink == Blink);
}

VOID
initialize_list_head(PLIST_HEAD head) {
    InitializeListHead(&head->entry);
    InitializeCriticalSectionAndSpinCount(&head->lock, 0x00FFFFFF);
    head->size = 0;

    return;
}

// Locked insert into a bucket, just call insertTailList with locks and increment size
VOID
locked_insert_tail(PLIST_HEAD list, PLIST_ENTRY entry) {
    EnterCriticalSection(&list->lock);
    InsertTailList(&list->entry, entry);
    list->size++;
    LeaveCriticalSection(&list->lock);
}

// Locked remove of the head, and it also checks if the list is empty, if so, return null
PLIST_ENTRY
locked_remove_head(PLIST_HEAD list) {
    EnterCriticalSection(&list->lock);

    // Check if list is empty
    if (IsListEmpty(&list->entry)) {
        LeaveCriticalSection(&list->lock);
        return NULL;
    }

    PLIST_ENTRY entry = RemoveHeadList(&list->entry);
    list->size--;
    LeaveCriticalSection(&list->lock);
    return entry;
}

// Iterate through the ready list, to find the greatest priorty bucket that has a ready thread
int
find_greatest_ready_priority() {
    // Iterate through the priorities, backwards
    for (int i = NUM_PRIORITIES - 1; i >= 0; i--) {
        if (!IsListEmpty(&ready_list[i].entry)) {
            return i;
        }
    }

    // Failed to find any ready threads
    return -1;
}


// Put the CPU to work by counting
// Pass in the thread's metadata
DWORD WINAPI
perform_busy_work(LPVOID lpParameter) {
    PTHREAD_METADATA my_meta = (PTHREAD_METADATA)lpParameter;

    // Use data type volatile to prevent the counting to be optimized by the compiler
    volatile ULONG64 count = 0;

    // For a very long time!
    while (count <= COUNT_TO) {
        count++;
    }

    // Measure how long the thread took
    LARGE_INTEGER end_time, freq;
    QueryPerformanceCounter(&end_time);
    QueryPerformanceFrequency(&freq);

    // Count how long the work took based on when you were initialzied
    double elapsed_ms =  (double)(end_time.QuadPart - my_meta->start_time.QuadPart) * 1000.0 / freq.QuadPart;
    // Calculate the index based on the pointer of the thread metadata array
    int id = (int)(my_meta - thread_metadata);
    printf("Thread %d finished in %.3f ms\n", id, elapsed_ms);
    return 0;
}

// Go through the running threads, and see if anything are done and if so, give it's cpu to the next highest-priority thread
VOID
handle_finished() {
    // Iterate through the different threads
    for (int i = 0; i < NUM_THREADS; i++) {
        PTHREAD_METADATA curr = &thread_metadata[i];

        // If its not running, it can't finish so just move on
        // Looking for threads that were running, but stopped and cpu is not in use
        if (curr->state != RUNNING) {
            continue;
        }

        // Check if its done, if not, let it continue
        // WAIT_OBJECT_0: means the thread exited
        // WAIT_TIMEOUT: still running
        if (WaitForSingleObject(curr->handle, 0) != WAIT_OBJECT_0) {
            continue;
        }

        // If it passed all the checks, the thread finished its work so update its state
        curr->state = DONE;

        // Get the next highest-priority ready thread
        int highest = find_greatest_ready_priority();

        // Check if there is any, and its valid!
        if (highest >= 0) {
            // Get the thread
            PLIST_ENTRY e = locked_remove_head(&ready_list[highest]);
            PTHREAD_METADATA next = (PTHREAD_METADATA) e;

            // Update the new thread's metadata
            next->state = RUNNING;
            next->ticks_at_curr_priority = 0;
            next->ticks_waiting = 0;
            ResumeThread(next->handle);
        }
    }
}

// Check if there are any ready threads that has a equal or greater priorty than the one that is running right now
VOID
switch_to_eligible_threads() {
    // Iterate through the threads
    for (int i = 0; i < NUM_THREADS; i++) {
        PTHREAD_METADATA curr = &thread_metadata[i];

        // Only look at runnign threads
        if (curr->state != RUNNING) {
            continue;
        }

        int highest = find_greatest_ready_priority();

        // If there are no ready threads, then there is no one older so just leave
        if (highest < 0) {
            break;
        }

        // Keep it like < since right now, it doesnt matter. Later on, use the elapsed time, prob
        if (curr->curr_priority < highest) {
            // Freeze the runner--it stops doing its work
            SuspendThread(curr->handle);
            curr->state = READY;

            // Put it back onto the ready list
            locked_insert_tail(&ready_list[curr->curr_priority], &curr->entry);

            // Get the higher-prioty thread and run it
            PLIST_ENTRY entry = locked_remove_head(&ready_list[highest]);
            // Given the entry is the first data in the thread_metadata struct, can use the pointer point to the entire thing
            PTHREAD_METADATA next = (PTHREAD_METADATA) entry;

            // Update the thread's state
            next->state = RUNNING;
            next->ticks_at_curr_priority = 0;
            next->ticks_waiting = 0;

            // Wake it up!
            ResumeThread(next->handle);
        }
    }
}

VOID
scheduler() {
    // First check if any of the currently running threads finished their work, if so, update status and allocate its cpu
    handle_finished();

    // Second check if there are any threads with higher or equal! priorities than the ones runnign right now
    switch_to_eligible_threads();
}

// Scheudler thread that wakes up every TICK_MS and checks if there are any cpus that need to be reallocated either
// Because there are higher prioritiy threads or if there are running threads that finished their task
DWORD WINAPI
scheduler_thread(LPVOID lpParameter) {
    while (TRUE) {
        // Triggered every tick_ms, unless shut_down event
        DWORD r = WaitForSingleObject(shutdown_event, TICK_MS);

        // If shutdown event was called, stop thread and leave
        if (r == WAIT_OBJECT_0) {
            break;
        }

        // Iterate through my threads to check on status and priority to reallocate cpu
        scheduler();
    }

    return 0;
}

VOID
initialize_system() {
    shutdown_event = CreateEvent(NULL, TRUE, FALSE, NULL);
    // Initialize the wait list
    InitializeCriticalSectionAndSpinCount(&wait_list_lock, 0x00FFFFFF);

    // Initialize the ready list
    for (int i = 0; i < NUM_PRIORITIES; i++) {
        initialize_list_head(&ready_list[i]);
    }

    // Initialize and assign one cpu to do all the work
    // Affinitiy mask: bitmask where each bit is a CPU core
    DWORD_PTR cpu = 1;

    // Start the timers
    LARGE_INTEGER frequency, start_time;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start_time);

    // Initialize each thread
    for (int i = 0; i < NUM_THREADS; i++) {
        // Records in the thread metadata when it was created
        QueryPerformanceCounter(&thread_metadata[i].start_time);

        // CREATE_SUSPENDED: means the thread is frozen. Has a handle but not running so we can decide when it runs
        threads[i] = CreateThread(NULL, 0, perform_busy_work, &thread_metadata[i], CREATE_SUSPENDED, NULL);

        // Set this thread to only run on this cpu core
        // TODO: later on expand ot more cores
        SetThreadAffinityMask(threads[i], cpu);

        // Set up the thread metadata
        thread_metadata[i].handle = threads[i];
        // Not linked to anything right now
        thread_metadata[i].entry.Flink = NULL;
        thread_metadata[i].entry.Blink = NULL;
        // Set up the base and current priority
        // All base priorities should be different
        thread_metadata[i].base_priority = i + 16;
        thread_metadata[i].curr_priority = i + 16;
        thread_metadata[i].ticks_at_curr_priority = 0;
        thread_metadata[i].ticks_waiting = 0;

        // Add the thread onto the ready list, specifically onto the correct age
        thread_metadata[i].state = READY;
        locked_insert_tail(&ready_list[thread_metadata[i].curr_priority], &thread_metadata[i].entry);
    }

    return;
}

VOID
cleanup_system() {

    for (int i = 0; i < NUM_THREADS; i++) {
        CloseHandle(threads[i]);
    }

    CloseHandle(schedule_thread);
    CloseHandle(shutdown_event);
}

int main(void) {
    initialize_system();

    // Wake up the highest-priority thread once; next time will be done by the scheudler thread
    int highest = find_greatest_ready_priority();
    PLIST_ENTRY e = locked_remove_head(&ready_list[highest]);
    PTHREAD_METADATA highest_thread = (PTHREAD_METADATA)e;

    // Update status and wake up
    highest_thread->state = RUNNING;
    ResumeThread(highest_thread->handle);

    schedule_thread = CreateThread(NULL, 0, scheduler_thread, NULL, 0, NULL);

    // Wait until all threads have finished
    WaitForMultipleObjects(NUM_THREADS, threads, TRUE, INFINITE);

    // Work is done, stop the schedule thread
    SetEvent(shutdown_event);
    WaitForSingleObject(schedule_thread, INFINITE);
    cleanup_system();
    return 0;
}

// QUESTIONS
// TODO: ask why all base priorities should be differnt, what if you run out, or its the idea in ours we dont, but in microsoft you said there was?
// TODO: since like you are prob going to have more threads, and if they are the same, don't they just bounce from one to the other
// TODO: i'm curious about how suspend thread works, like hwo it just knows where to pick off again
