#!/usr/bin/env bash
# Compile the actual queue in isolation, with bounds and UB checks.
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
out=$(mktemp -d)
{
  printf '#include <stdint.h>\n#include <string.h>\n#include <assert.h>\n'
  sed -n '/^#define SBEMU_DIRECT_BUFFER_SIZE /,/^int SBEMU_DrainDirect(/p' "$repo/src/sbemu/sbemu.c"
  sed -n '/^int SBEMU_DrainDirect(/,/^}/ { /^int SBEMU_DrainDirect(/!p; }' "$repo/src/sbemu/sbemu.c"
  cat <<'EOF'
int main(void) {
    int16_t dst[1026];
    for (unsigned n=0; n<=1025; ++n) {
        SBEMU_DirectCount=0;
        memset(dst,0x5a,sizeof(dst));
        for(unsigned j=0;j<n;j++) SBEMU_WriteDirect((j*13+j/256)&255);
        unsigned want=n>1024?1024:n;
        assert(SBEMU_DirectCount==want);
        assert(!SBEMU_DrainDirect(dst+1,want?want-1:0));
        assert(SBEMU_DirectCount==want && dst[1]==0x5a5a);
        assert(SBEMU_DrainDirect(dst+1,1024)==(want>=3?want:0));
        assert(SBEMU_DirectCount==(want>=3?0:want));
        for(unsigned j=0;j<2048;j++)
            assert(((uint8_t*)(dst+1))[j]==(want>=3 && j<want?((j*13+j/256)&255):0x5a));
        assert(dst[0]==0x5a5a && dst[1025]==0x5a5a);
    }
    for(unsigned i=0;i<100000;i++) SBEMU_WriteDirect(77);
    assert(SBEMU_DrainDirect(dst,1024)==1024 && SBEMU_DirectCount==0);
    for(unsigned j=0;j<1024;j++) assert(((uint8_t*)dst)[j]==77);
}
EOF
} >"$out/test.c"
gcc -O2 -std=gnu17 -fsanitize=undefined -fno-sanitize-recover=all "$out/test.c" -o "$out/test"
"$out/test"
echo PASS direct DAC capacity, canaries, ordering, saturation and reuse

# Compile the production Q12 converter too. Check every accepted FIFO size
# against independently computed sample positions and both output guards.
{
  printf '#include <stdint.h>\n#include <assert.h>\n#define PCM_CV_TYPE_S int16_t\n#define mpxplay_debugf(...)\n'
  sed -n '/^unsigned int mixer_speed_lq(/,/^}/p' "$repo/src/mpxplay/au_cards/au_base.c"
  cat <<'EOF'
int main(void) {
    int16_t x[1024], y[1026];
    for(unsigned i=0;i<1024;i++) x[i]=(int16_t)(i*12345+23);
    for(unsigned n=3;n<=1024;n++) {
        const unsigned periods[]={1, 144, 287, 288, 289, 576, 1024};
        for(unsigned k=0;k<sizeof periods/sizeof *periods;k++) {
            unsigned p=periods[k];
            y[0]=y[p+1]=123;
            assert(mixer_speed_lq(y+1,1024,x,n,1,n,p)==p);
            assert(y[0]==123 && y[p+1]==123);
            for(unsigned i=0;i<p;i++) {
                unsigned q=(uint64_t)i*n*4096/p, j=q>>12;
                int t=q&4095;
                assert(y[i+1]==(x[j]*(4096-t)+x[j+1<n?j+1:j]*t)/4096);
            }
        }
    }
    assert(!mixer_speed_lq(y,0,x,288,1,288,288));
    assert(!mixer_speed_lq(y,288,x,288,1,288,0));
    assert(!mixer_speed_lq(y,288,x,288,1,0,288));
    assert(mixer_speed_lq(y,287,x,288,1,288,288)==287);
    assert(mixer_speed_lq(y,7,x,4,2,1,2)==6);
    for(int c=0;c<2;c++) {
        assert(y[c]==x[c] && y[c+2]==(x[c]+x[c+2])/2 && y[c+4]==x[c+2]);
    }
}
EOF
} >"$out/period.c"
gcc -O2 -std=gnu17 -fsanitize=undefined -fno-sanitize-recover=all "$out/period.c" -o "$out/period"
"$out/period"
echo PASS direct DAC Q12, 3-1024 inputs, seven periods, fractional phase, caps and guards
