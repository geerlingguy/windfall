// SPDX-License-Identifier: MIT
// For first.sh: enough of Metal for clang++ to compile the matrix kernels of metal/llama.cpp/nvidia.metal on Linux, as Metal's compiler would on a Mac.
typedef unsigned char uchar; typedef unsigned short ushort; typedef unsigned int uint; typedef unsigned long ulong; typedef _Float16 half;
typedef unsigned long uint64_t; typedef int int32_t; typedef short int16_t;
#define V(T) typedef T T##2 __attribute__((ext_vector_type(2))); typedef T T##3 __attribute__((ext_vector_type(3))); typedef T T##4 __attribute__((ext_vector_type(4)));
V(uint) V(ushort) V(half) V(float) V(uchar) V(char) V(int)
typedef ushort4 packed_ushort4 __attribute__((aligned(2)));
struct packed_uint3 { uint x, y, z; };
#define uint3(...) unpacked(__VA_ARGS__)
#define device __attribute__((address_space(1)))
#define constant const __attribute__((address_space(2)))
#define threadgroup __attribute__((address_space(3)))
#define thread
#define kernel __attribute__((always_inline))
template<class T> struct El; 
#define E4(T) template<> struct El<T##4>{ typedef T t; enum{n=4}; }; template<> struct El<T##2>{ typedef T t; enum{n=2}; };
E4(uint) E4(ushort) E4(half) E4(float) E4(uchar) E4(char) E4(int)
template<class R, class A> inline R mk(A a) { if constexpr (__is_same(A, typename El<R>::t) || __is_arithmetic(A)) return (R)(typename El<R>::t)a; else return __builtin_convertvector(a, R); }
template<class R, class A, class B> inline R mk(A a, B b) { if constexpr (!__is_arithmetic(A)) return (R){a.x, a.y, b.x, b.y}; else return (R){(typename El<R>::t)a, (typename El<R>::t)b}; }
template<class R, class A, class B, class C, class D> inline R mk(A a, B b, C c, D d) { typedef typename El<R>::t t; return (R){(t)a,(t)b,(t)c,(t)d}; }
#define uint4(...) mk<uint4>(__VA_ARGS__)
#define uint2(...) mk<uint2>(__VA_ARGS__)
#define half4(...) mk<half4>(__VA_ARGS__)
#define half2(...) mk<half2>(__VA_ARGS__)
#define float4(...) mk<float4>(__VA_ARGS__)
#define ushort4(...) mk<ushort4>(__VA_ARGS__)
#define uchar4(...) mk<uchar4>(__VA_ARGS__)
#define char4(...) mk<char4>(__VA_ARGS__)
#define int2(...) mk<int2>(__VA_ARGS__)
#define int4(...) mk<int4>(__VA_ARGS__)
#define float2(...) mk<float2>(__VA_ARGS__)
template<class R, class A> inline R as_type(A a) { return __builtin_bit_cast(R, a); }
struct half4x4 { half4 c[4]; half4 & operator[](int i) { return c[i]; } const half4 & operator[](int i) const { return c[i]; } };
inline int min(int a, int b) { return a < b ? a : b; }
inline float max(float a, float b) { return a > b ? a : b; }
inline float2 max(float2 a, float2 b) { return a > b ? a : b; }
inline float4 max(float4 a, float4 b) { return a > b ? a : b; }
inline float4 abs(float4 a) { return __builtin_elementwise_abs(a); }
extern "C" { float4 air_simd_sum(float4) __asm("air.simd_sum.v4f32") __attribute__((convergent)); half2 air_fma(half2, half2, half2) __asm("air.fma.v2f16"); void air_barrier(int, int) __asm("air.wg.barrier") __attribute__((convergent)); void air_simdgroup_barrier(int, int) __asm("air.simdgroup.barrier") __attribute__((convergent));
float4 windfall_matmul8x16(float4, half4, half4, half4) __asm("air.windfall_matmul8x16") __attribute__((convergent)); }
inline half2 fma(half2 a, half2 b, half2 c) { return air_fma(a, b, c); }
extern "C" float air_fma1(float, float, float) __asm("air.fma.f32");
extern "C" half2 air_rint(half2) __asm("air.rint.v2f16");
inline half2 rint(half2 a) { return air_rint(a); }
inline float fma(float a, float b, float c) { return air_fma1(a, b, c); }
inline float4 fma(float4 a, float4 b, float4 c) { return float4(fma(a.x, b.x, c.x), fma(a.y, b.y, c.y), fma(a.z, b.z, c.z), fma(a.w, b.w, c.w)); }
extern "C" float air_shuffle_xor(float, ushort) __asm("air.simd_shuffle_xor.f32") __attribute__((convergent));
inline float simd_shuffle_xor(float a, ushort n) { return air_shuffle_xor(a, n); }
inline float4 simd_sum(float4 a) { return air_simd_sum(a); }
namespace mem_flags { enum { mem_none = 0, mem_threadgroup = 2 }; }
inline void threadgroup_barrier(int f) { air_barrier(f, 1); }
inline void simdgroup_barrier(int f) { air_simdgroup_barrier(f, 1); }
struct ggml_metal_kargs_mul_mm { int32_t ne00; int32_t ne02; uint64_t nb01; uint64_t nb02; uint64_t nb03; int32_t ne12; uint64_t nb10; uint64_t nb11; uint64_t nb12; uint64_t nb13; int32_t ne0; int32_t ne1; int16_t r2; int16_t r3; };
struct ggml_metal_kargs_mul_mv { int32_t ne00; int32_t ne01; int32_t ne02; uint64_t nb00; uint64_t nb01; uint64_t nb02; uint64_t nb03; int32_t ne10; int32_t ne11; int32_t ne12; uint64_t nb10; uint64_t nb11; uint64_t nb12; uint64_t nb13; int32_t ne0; int32_t ne1; int32_t nr0; int16_t r2; int16_t r3; };
inline uint3 unpacked(device const packed_uint3 & v) { return {v.x, v.y, v.z}; }
