/* New3DS integration additions by Kevin Boggs. */
static Thread sound_reader;
static Handle sound_reader_file;
static char sound_reader_path[160];
static u64 sound_reader_file_size;
static LightEvent sound_start,sound_wake,sound_finished;
static unsigned char *sound_destination;
static u32 sound_read_offset,sound_read_bytes;
static int sound_busy,sound_done,sound_cancel,sound_urgent,sound_result,sound_stop,sound_exit_registered;
void n3ds_sound_read_shutdown(void);
/* Kevin Boggs: sound_read_worker */
static void sound_read_worker(void *unused)
{
    (void)unused;
    for(;;) {
        LightEvent_Wait(&sound_start);
        __sync_synchronize();
        if(__atomic_load_n(&sound_stop,__ATOMIC_ACQUIRE)) break;
        /* Sound samples use a separate persistent read-only handle; never hold
         * the shared map/texture stream lock while waiting on SD reads. */
        u32 done=0;
        u32 target=sound_read_bytes;
        u64 base_offset=(u64)sound_read_offset;
        unsigned char *dst=sound_destination;
        while(done<target && !__atomic_load_n(&sound_cancel,__ATOMIC_ACQUIRE)) {
            u32 bytes=target-done,got=0;if(bytes>16384) bytes=16384;
            if(R_FAILED(FSFILE_Read(sound_reader_file,&got,base_offset+done,dst+done,bytes)) || !got || got>bytes) break;
            done+=got;
            if(done<target && !__atomic_load_n(&sound_urgent,__ATOMIC_ACQUIRE)) LightEvent_WaitTimeout(&sound_wake,250000LL);
        }
        sound_result=(done==target);
        __atomic_store_n(&sound_done,1,__ATOMIC_RELEASE);
        LightEvent_Signal(&sound_finished);
    }
}
/* Kevin Boggs: n3ds_sound_read_begin */
int n3ds_sound_read_begin(const char *path,void *data,unsigned int offset,unsigned int bytes)
{
    if(sound_busy || !path || strncmp(path,"sdmc:/",6) || !data || !bytes || strlen(path)>=sizeof(sound_reader_path)) return 0;
    if(!sound_reader_file || strcmp(sound_reader_path,path)!=0) {
        if(sound_reader_file) {FSFILE_Close(sound_reader_file);sound_reader_file=0;sound_reader_path[0]=0;sound_reader_file_size=0;}
        if(R_FAILED(FSUSER_OpenFileDirectly(&sound_reader_file,ARCHIVE_SDMC,fsMakePath(PATH_EMPTY,NULL),fsMakePath(PATH_ASCII,path+5),FS_OPEN_READ,0))) return 0;
        u64 size=0;
        if(R_FAILED(FSFILE_GetSize(sound_reader_file,&size))) {FSFILE_Close(sound_reader_file);sound_reader_file=0;return 0;}
        strcpy(sound_reader_path,path);sound_reader_file_size=size;
    }
    if((u64)offset>sound_reader_file_size || (u64)bytes>sound_reader_file_size-(u64)offset) return 0;
    if(!sound_reader) {
        LightEvent_Init(&sound_start,RESET_ONESHOT);
        LightEvent_Init(&sound_wake,RESET_ONESHOT);
        LightEvent_Init(&sound_finished,RESET_ONESHOT);
        sound_stop=0;
        s32 priority=0x30;svcGetThreadPriority(&priority,CUR_THREAD_HANDLE);
        sound_reader=threadCreate(sound_read_worker,NULL,16384,priority<0x3d?priority+2:priority,-2,false);
        if(!sound_reader) return 0;
        if(!sound_exit_registered) {atexit(n3ds_sound_read_shutdown);sound_exit_registered=1;}
    }
    sound_destination=data;sound_read_offset=offset;sound_read_bytes=bytes;
    sound_cancel=0;sound_urgent=0;sound_result=0;
    __atomic_store_n(&sound_done,0,__ATOMIC_RELEASE);
    LightEvent_Clear(&sound_finished);
    sound_busy=1;
    __sync_synchronize();
    LightEvent_Signal(&sound_start);
    return 1;
}
/* 0 = still running, 1 = full read, -1 = failed/cancelled. */
/* Kevin Boggs: n3ds_sound_read_collect */
int n3ds_sound_read_collect(int wait)
{
    if(!sound_busy) return -1;
    if(!__atomic_load_n(&sound_done,__ATOMIC_ACQUIRE)) {
        if(!wait) return 0;
        __atomic_store_n(&sound_urgent,1,__ATOMIC_RELEASE);
        LightEvent_Signal(&sound_wake);
        LightEvent_Wait(&sound_finished);
    }
    int success=sound_result;
    sound_busy=0;sound_destination=NULL;
    return success?1:-1;
}
/* Kevin Boggs: n3ds_sound_read_shutdown */
void n3ds_sound_read_shutdown(void)
{
    if(sound_busy) {
        __atomic_store_n(&sound_cancel,1,__ATOMIC_RELEASE);
        LightEvent_Signal(&sound_wake);
        LightEvent_Wait(&sound_finished);
        sound_busy=0;sound_destination=NULL;
    }
    if(sound_reader) {
        __atomic_store_n(&sound_stop,1,__ATOMIC_RELEASE);
        LightEvent_Signal(&sound_start);
        threadJoin(sound_reader,U64_MAX);
        threadFree(sound_reader);
        sound_reader=NULL;
    }
    if(sound_reader_file) {
        FSFILE_Close(sound_reader_file);sound_reader_file=0;
        sound_reader_path[0]=0;sound_reader_file_size=0;
    }
}
