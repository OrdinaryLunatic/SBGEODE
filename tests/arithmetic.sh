#!/usr/bin/env bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/.." && pwd)
tmp=$(mktemp -d)
echo "$tmp"
cd "$tmp"
echo '#include <stdint.h>' > dc.c
sed -n '/^static int32_t MAIN_DCx1/,/^}/p' "$repo/src/main.c" >>dc.c
cat >>dc.c <<'EOF'
#include <stdio.h>
int main(void){
 int16_t block[576];
 for(int i=0;i<200;i++){
  for(int j=0;j<576;j++) block[j]=i<2?(j&2?32767:-32768):(int16_t)(i*7919+j*97);
  MAIN_DCBlock(block,288);
  fwrite(block,2,576,stdout);
 }
}
EOF
cat > opl.cpp <<'EOF'
#include "dbopl.cpp"
#include <stdio.h>
int main(){
 for(int stereo=0;stereo<=1;stereo++){
  DBOPL::Chip chip(stereo);
  chip.Setup(48000);
  chip.Reset();
  if(stereo)chip.WriteReg(0x105,1);
  for(int op=16;op<=21;op++){
    chip.WriteReg(0x20+op,1);chip.WriteReg(0x40+op,0);
    chip.WriteReg(0x60+op,0xf1);chip.WriteReg(0x80+op,0x72);
  }
  for(int i=6;i<9;i++){
   chip.WriteReg(0xa0+i,0x94);chip.WriteReg(0xb0+i,0x11);
   chip.WriteReg(0xc0+i,0x30);
  }
  chip.WriteReg(0xbd,0x3f);
  int16_t buf[576];
  for(int i=0;i<50;i++){int n=chip.Generate(buf,288);fwrite(buf,2,n,stdout);}
 }
}
EOF
gcc -O2 -std=gnu17 -fsanitize=undefined dc.c -o dc
g++ -O2 -std=gnu++17 -DSBEMU -I"$repo/src/sbemu" -fsanitize=undefined opl.cpp -o opl
for t in dc opl; do
 ./$t >$t.pcm 2>"$t.ubsan"
 cat "$t.ubsan"; test ! -s "$t.ubsan"
 sha256sum $t.pcm
done
