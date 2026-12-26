// Spec 102. From the repository's root, after a release build:
// clang++ -std=c++17 -O2 -Iduckdb/src/include specs/102-memory-in-the-pool/research/allocator_bench.cpp -o /tmp/bench \
//   -Lbuild/release/src -lduckdb -Wl,-rpath,$PWD/build/release/src
#include "duckdb.hpp"
#include "duckdb/common/stl_allocator.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include <chrono>
#include <thread>
#include <cstdio>
using namespace duckdb; using C=std::chrono::steady_clock;
template<class F> double ns(int threads,idx_t n,F f){ std::vector<std::thread> t; auto a=C::now(); for(int i=0;i<threads;i++) t.emplace_back([&]{for(idx_t k=0;k<n;k++) f();}); for(auto&x:t) x.join(); return std::chrono::duration<double,std::nano>(C::now()-a).count()/n; }
volatile char sink;
int main(){ DuckDB db(nullptr); Connection con(db); con.Query("SET memory_limit='8GB'"); auto &bm=BufferManager::GetBufferManager(*db.instance); auto &ba=BufferAllocator::Get(*db.instance);
 printf("%8s %3s %10s %10s %10s\n","bytes","thr","malloc","reserve+m","BufferAll");
 for(idx_t sz: {256ull,4096ull,65536ull,1048576ull,33554432ull}) for(int th:{1,8}){ idx_t n= sz>=1048576?2000:200000; double best[3]={1e18,1e18,1e18};
  for(int r=0;r<5;r++){
   best[0]=std::min(best[0],ns(th,n,[&]{char*p=(char*)::operator new(sz);p[0]=1;sink=p[0];::operator delete(p);}));
   best[1]=std::min(best[1],ns(th,n,[&]{bm.ReserveMemory(sz);char*p=(char*)::operator new(sz);p[0]=1;sink=p[0];::operator delete(p);bm.FreeReservedMemory(sz);}));
   best[2]=std::min(best[2],ns(th,n,[&]{auto p=ba.AllocateData(sz);p[0]=1;sink=p[0];ba.FreeData(p,sz);})); }
  printf("%8llu %3d %8.0fns %8.0fns %8.0fns\n",(unsigned long long)sz,th,best[0],best[1],best[2]); }
 // growth: append 32 MB in 9 KB values into a doubling vector
 std::vector<uint8_t> src(9216,7); for(int r=0;r<2;r++){ for(int k=0;k<2;k++){ double b=1e18; for(int i=0;i<15;i++){ auto a=C::now(); if(k==0){ std::vector<uint8_t> v; for(int j=0;j<3640;j++) v.insert(v.end(),src.begin(),src.end()); sink=v[5]; } else { duckdb::vector<uint8_t,false,stl_allocator<uint8_t>> v{stl_allocator<uint8_t>(ba)}; for(int j=0;j<3640;j++) v.insert(v.end(),src.begin(),src.end()); sink=v[5]; } b=std::min(b,std::chrono::duration<double,std::milli>(C::now()-a).count()); } printf("grow to 33 MB, %s: %.2f ms\n",k?"stl_allocator<BufferAllocator>":"std::allocator",b);} }
 { duckdb::vector<uint8_t,false,stl_allocator<uint8_t>> v{stl_allocator<uint8_t>(ba)}; double b=1e18,c=1e18; for(int i=0;i<15;i++){ v.clear(); auto a=C::now(); v.resize(33000000); b=std::min(b,std::chrono::duration<double,std::milli>(C::now()-a).count()); std::vector<uint8_t> w; w.reserve(33000000); memset(w.data(),1,33000000); a=C::now(); w.resize(33000000); c=std::min(c,std::chrono::duration<double,std::milli>(C::now()-a).count()); } printf("resize 33 MB in place (zero fill): stl_allocator %.2f ms, std %.2f ms\n",b,c); }
 con.Query("SET memory_limit='20MB'"); try { duckdb::vector<uint8_t,false,stl_allocator<uint8_t>> v{stl_allocator<uint8_t>(ba)}; try { for(int j=0;j<4000;j++) v.insert(v.end(),src.begin(),src.end()); } catch(std::exception&e){ printf("refused at size %zu cap %zu, counted %llu: %.120s\n",v.size(),v.capacity(),(unsigned long long)bm.GetUsedMemory(),e.what()); } } catch(...){} printf("after: %llu\n",(unsigned long long)bm.GetUsedMemory());
 auto p=ba.AllocateData(70000); printf("alignment of 70000: %llu\n",(unsigned long long)((uintptr_t)p%64)); ba.FreeData(p,70000); }
