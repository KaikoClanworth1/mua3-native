// Offline check of ips::MoveAside (src/core/ips_move.h) at one place of the game's code: a real mod patch that stays, and
// made-up patches with a piece of their own at the same place. Crash report dd960b: Slot Expansion 17 and a costume patch
// both use main+0x431eb4. Needs the game's main as a flat image (mods\.exefs\nso\main.bin) and the mod's .ips file:
//   cl /O2 /EHsc /std:c++20 /I src tests\ips_move_check.cpp
//   ips_move_check <main.bin> <mod.ips> 159d340
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include "core/ips_move.h"
using u8=std::uint8_t; using u32=std::uint32_t; using u64=std::uint64_t;
static std::vector<u8> rd(const char*p){std::ifstream f(p,std::ios::binary);return {std::istreambuf_iterator<char>(f),{}};}
int main(int c,char**v){
  auto img=rd(v[1]); auto slot=ips::Parse(rd(v[2])); const u64 text=std::stoull(v[3],0,16);
  ips::CodeImage I{[&](u64 a){u32 w;std::memcpy(&w,&img[a],4);return w;},text,(text+4095)&~4095ull,0x8004000};
  const u64 P=0x431eb4; auto sw=ips::CodeWords({&slot},I);
  printf("slot: %zu words, error '%s'\n",sw.size(),slot.error.c_str());
  for(u64 a=P-16;a<P+20;a+=4) printf("  %llx game %08x slot %s%08x free %d\n",a,I.read(a),sw.count(a)?"":"-",sw.count(a)?sw[a]:0,I.Free(a));
  u64 n=0; while(n<3&&I.Free(P+n*4)) n++;
  auto b=[&](u64 from,u64 to){return 0x14000000u|(u32((to-from)>>2)&0x3ffffff);};
  auto word=[](u64 a,u32 w){return ips::Record{a,{u8(w),u8(w>>8),u8(w>>16),u8(w>>24)}};};
  // game instructions to hook that Slot does not change and that are no relative ones
  auto hook_at=[&](u64 near_){for(u64 a=near_;;a-=4) if(!I.Free(a)&&!sw.count(a)&&ips::RelKind(I.read(a))==ips::Rel::None&&!ips::EndsFlow(I.read(a))) return a;};
  int fails=0;
  auto run=[&](const char*name,std::vector<ips::Record> rec,bool want){
    ips::Patch m; m.records=rec; auto before=ips::CodeWords({&m},I); auto pre=m.records.size();
    std::set<u64> used; for(auto&[a,w]:sw)used.insert(a); for(auto&[a,w]:before)used.insert(a);
    ips::Moved mv; std::string why; auto r=ips::MoveAside({&m},sw,used,mv,I,why); auto after=ips::CodeWords({&m},I);
    bool ok=bool(r)==want; 
    if(r){ for(auto&[a,w]:after) if(sw.count(a)&&sw[a]!=w){ok=false;printf("   still clashes at %llx\n",a);}
      // follow both versions from every hook: the same instructions, the same exits
      for(auto&[h,w]:before) if(!I.Free(h)){ u64 x=h,y=h; for(int k=0;k<40;k++){
          u32 p=before.count(x)?before[x]:I.read(x), q=after.count(y)?after[y]:I.read(y);
          auto kp=ips::RelKind(p),kq=ips::RelKind(q);
          if(kp!=kq){ok=false;printf("   differs at %llx / %llx\n",x,y);break;}
          if(kp==ips::Rel::None){ if(p!=q){ok=false;printf("   differs at %llx / %llx\n",x,y);} if(ips::EndsFlow(p))break; x+=4;y+=4;}
          else{ u64 t=ips::RelTarget(kp,p,x),u=ips::RelTarget(kq,q,y); bool ft=before.count(t)&&I.Free(t);
            if(!ft){ if(t!=u){ok=false;printf("   exit %llx became %llx\n",t,u);} if((p&0xFC000000)==0x14000000)break; x+=4;y+=4;} else {x=t;y=u;} } } }
      for(auto&[a,w]:after) if(I.Free(a)&&!before.count(a)) printf("   new place %llx: %08x\n",a,w);
    } else if(m.records.size()!=pre) ok=false;
    printf("%s %s: moved %d%s%s\n",ok?"OK  ":"FAIL",name,r?int(*r):-1,why.empty()?"":" - ",why.c_str()); fails+=!ok; };
  printf("free words at the place: %llu\n",n);
  const u64 H=hook_at(P-32),H2=hook_at(H-4); const u32 orig=I.read(H);
  std::vector<ips::Record> one{word(H,b(H,P))}; 
  { auto r=one; std::vector<u32> body; if(n==3){body={orig,0xd503201f,b(P+8,H+4)};} else if(n==2) body={orig,b(P+4,H+4)}; else body={b(P,H+4)};
    for(u64 i=0;i<body.size();i++) r.push_back(word(P+i*4,body[i])); run("one piece, hook and return",r,true);
    auto two=r; two.push_back(word(H2,b(H2,P))); run("two hooks to the piece",two,true);
    auto d=r; u8 q[8]; u64 ad=0x8004000+P; std::memcpy(q,&ad,8); d.push_back({I.code_end+0x1000,std::vector<u8>(q,q+8)}); run("data points to the piece: refused",d,false);
    auto fl=r; fl.pop_back(); if(n>1) run("the piece runs on past its end: refused",fl,false);
  }
  // a chain over two pads: the piece at P goes on in another pad that Slot does not use
  for(u64 a=P+16;a<text;a+=4) if(I.Free(a)&&I.Free(a+4)&&!sw.count(a)&&!sw.count(a+4)&&ips::EndsFlow(I.read(a-4))){
    auto r=one; r.push_back(word(P,b(P,a))); r.push_back(word(a,orig)); r.push_back(word(a+4,b(a+4,H+4))); run("a chain of two pieces",r,true); break; }
  printf("%d failed\n",fails); return fails; }
