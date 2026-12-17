"""Exercise the actual generated RTP setters with a deterministic delayed reader."""
import importlib.util
import subprocess
from pathlib import Path
from tempfile import TemporaryDirectory

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('lifecycle', root/'tools/instrument-lifecycle.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
source = module.instrument_rtp((root/'vendor/uxplay/lib/raop_rtp.c').read_text(), False)
setters = source[source.index('void\nraop_rtp_set_metadata('):source.index('void\nraop_rtp_remote_control_id(')]
prefix = r'''
#include <stdlib.h>
#include <assert.h>
#include <string.h>
static int live, locked, refuse;
static void *alloc(size_t n) {
    if(refuse)return NULL;
    void *p=malloc(n);assert(p);++live;return p;
}
static void release(void *p) {
    if(p){assert(locked);--live;free(p);}
}
#define malloc alloc
#define free release
#define MUTEX_LOCK(m) do {assert(!locked);locked=1;} while(0)
#define MUTEX_UNLOCK(m) do {assert(locked);locked=0;} while(0)
typedef struct { unsigned char *metadata,*coverart;int metadata_len,coverart_len; } raop_rtp_t;
'''
test = r'''
#undef free
int main(void) {
    raop_rtp_t r={0};char bytes[65536]={0};
    for(int i=0;i<1000;++i) {
        bytes[0]=(char)i;
        raop_rtp_set_coverart(&r,bytes,sizeof bytes);
        raop_rtp_set_metadata(&r,bytes,16);
        assert(!locked && live==2 && r.coverart[0]==(unsigned char)i);
    }
    unsigned char *worker=r.coverart;r.coverart=NULL;r.coverart_len=0;
    raop_rtp_set_coverart(&r,bytes,32);
    assert(live==3 && worker[0]==(unsigned char)999);
    free(worker);--live;
    refuse=1;raop_rtp_set_coverart(&r,bytes,12);refuse=0;
    raop_rtp_set_coverart(&r,bytes,2097153);
    raop_rtp_set_metadata(&r,bytes,65537);
    assert(live==2 && r.coverart_len==32 && r.metadata_len==16);
    free(r.metadata);free(r.coverart);
}
'''
with TemporaryDirectory() as directory:
    exe = Path(directory)/'ownership'
    subprocess.run(['cc','-x','c','-fsanitize=address,undefined','-o',str(exe),'-'],
                   input=prefix+setters+test, text=True, check=True)
    subprocess.run([exe],check=True)
print('PASS: 1000 pending artwork updates, worker handoff, allocation failure and limits')
