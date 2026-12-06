#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* bn_mul_mont through sarcasm: rp = ap*bp*R^-1 mod n, R = 2^(64*num). The
   dispatcher's upstream tail branches (cbnz bn_mul8x_mont_neon, b.eq
   __bn_sqr8x_mont, b.eq __bn_mul4x_mont, and __bn_sqr8x_mont's b.ne
   __bn_mul4x_mont) are kept verbatim and convert through the tailcall B1
   pass (annotated calls of the variant bodies whose stack words marshal from
   the jumper's incoming argument slots, then the shared-epilogue returns).
   The dynamic tp[] scratch below sp becomes a GC-allocated `.alloca`
   region. The vectors here were produced by an independent word-level REDC
   reference and verified against the defining identity a*b == result*R
   (mod n). */
extern int bn_mul_mont(unsigned long *rp, const unsigned long *ap,
                       const unsigned long *bp, const unsigned long *np,
                       const unsigned long *n0p, int num);

static const unsigned long v_n6[6] = {
    0xc735df5ef7697fb9UL, 0x1de9ea6670d3da1fUL, 0x17346b4501eaf614UL, 0xf149f542e935b870UL,
    0xce97b5bdf073eed1UL, 0x823c3af5950cddd9UL,
};
static const unsigned long v_a6[6] = {
    0xb16e2d5cabeb9592UL, 0x19322fed157cf9c6UL, 0x5ac96628c4381836UL, 0x04762a223c9f90c9UL,
    0xfc9799a707e36d60UL, 0x00181c3cc9ed0248UL,
};
static const unsigned long v_b6[6] = {
    0xa5f80a0a58994953UL, 0x7bf78a4d9f8f5ffbUL, 0x76ab14759da618fdUL, 0x175e99412607ad5fUL,
    0xb6a20bb02edf0743UL, 0x01b0d1851d4a2b12UL,
};
static const unsigned long v_r6[6] = {
    0xc46b62e3dad52a60UL, 0x71cd310a197053adUL, 0x06ee11d723157ebeUL, 0xbcb8f1f14ba235e8UL,
    0x97f5226082204d8eUL, 0x7062848e0b7e32a9UL,
};
static const unsigned long v_n0_6[1] = { 0xbefe3b11f3092977UL };
static const unsigned long v_n30[30] = {
    0x80ca17b703be0e67UL, 0xe16682717c9bbfaeUL, 0x3ff4bb8cf703c9ffUL, 0xaad1426810872756UL,
    0xe98d7c358a84c15cUL, 0x118dc10e774520d7UL, 0xacd51e6699f9823cUL, 0x83d9fca716c40a33UL,
    0x0bc4621b94398520UL, 0xd30aad4b45038e22UL, 0x1025dbe58e725d57UL, 0x4d6bfd8fa506bfc5UL,
    0xd9a54a0d7b25331fUL, 0x443658625af0f3e0UL, 0xa7cda6c23fc86ee6UL, 0x33354fc7eefadf23UL,
    0xe065e3eb74113cb0UL, 0xaa58695187b8a518UL, 0xf1048aa604f0d0f2UL, 0x121213ca8212f7c6UL,
    0x5560eaba017ad051UL, 0xb5c36ec124ce01e1UL, 0xa8486261790b2f7cUL, 0x2ac7e1da6099d795UL,
    0x138411eb0dde6d08UL, 0x7f1ff9fe966844aaUL, 0x1348486129fc1d9dUL, 0x37106d208ead31c8UL,
    0x06f1e77124ed49b1UL, 0x9628a575eff35b61UL,
};
static const unsigned long v_a30[30] = {
    0x1c63373ac55ef186UL, 0x879951fff4f991a8UL, 0xaba601ca242780aaUL, 0x7442a1244e2e3761UL,
    0x6a8f69260a228ba8UL, 0xa99226f446db4bc4UL, 0x0a4adb41ce779a93UL, 0x458c3cdb2d665a7bUL,
    0x4cdead2e2791eef8UL, 0xd8fba355f4687101UL, 0xc777b54b2790ae2cUL, 0x76e99afdd579c4c9UL,
    0x9027b9ad0a831788UL, 0xc3a671c462dcec66UL, 0x7ef077e0597ee18bUL, 0x95365d68577a296eUL,
    0x77d6a830d103b91fUL, 0x0b9ab36679d6dedbUL, 0xeed66a5ac86b7f7fUL, 0xdec4ac467888fa7aUL,
    0x984c6df8d13d74f3UL, 0x2b833e28e1ae6a00UL, 0xbbc9a6e0708963bbUL, 0x84eb1e73c7f3c8a0UL,
    0x701861c0d092e07fUL, 0x4669165f4bb19d02UL, 0xc7154f271fb661b4UL, 0x6a94427d2f84ea0fUL,
    0xc4e145896fa19d46UL, 0x01f0d1351e956a7dUL,
};
static const unsigned long v_b30[30] = {
    0x1a644d9287a0eabfUL, 0xd72f9ecdd454f1e8UL, 0x607741867c362491UL, 0xd11776a4d15703e0UL,
    0x4166c3fba8094805UL, 0x31007342a41b657aUL, 0x1bb039fa5868c99bUL, 0xb33bfa31b3e174ebUL,
    0xf6a11b92cf58440cUL, 0x949606b3283c4412UL, 0xf1689e5fe87212b0UL, 0xf8d07ea044f2d5a4UL,
    0xd911b0dc27a40502UL, 0xfbd67b31d729a460UL, 0x52d037e4b85a4eabUL, 0xc9782a58cb26e7a5UL,
    0xb87ec0d17259023bUL, 0x14180ee8121e3cc4UL, 0x36d288d4652ea613UL, 0xe50008d80c386144UL,
    0xcdabc3ea49400b81UL, 0x382a0c2d09ba039aUL, 0xd4621dc481b81040UL, 0xcaf4a2a116716583UL,
    0xf0604517eecda947UL, 0xff977125b30b0b98UL, 0x4e3d69675125ff0fUL, 0x75f93a5ff1eeddeeUL,
    0x95c13a7910f44ac0UL, 0x01b6880c41e6dc09UL,
};
static const unsigned long v_r30[30] = {
    0x0bfb272276cb971fUL, 0xe39c2a091a6ab11eUL, 0x4d3d83496b8f107cUL, 0x66eb472495745948UL,
    0x1ec2854f689a6f4eUL, 0xcf9a5ef7e7276ae7UL, 0xcbd212eb44a12d4cUL, 0x3bcf547d7e59e2f2UL,
    0x129e4eb8a9855ca4UL, 0xaf976724579986c2UL, 0x3ad40ec2f95c1dd2UL, 0x2e197146888a7e4aUL,
    0xcd96505e7da9a61dUL, 0xc72da8af8e2594e6UL, 0x73238427f8dee4d1UL, 0x7266f321102feec7UL,
    0x11a4e6187ad61ea0UL, 0x2274394c22688037UL, 0x9d7e35febad13f88UL, 0xa0b998283650ee20UL,
    0x30c2dcdffac980b5UL, 0x263c5b04c22469afUL, 0x465fff1c8e997368UL, 0x4d8e2019bf0e1e89UL,
    0x8a0a1ff0aab91fd6UL, 0xe1ac95949ee754e8UL, 0xc21f800c05ecb3f1UL, 0x11dc09bcc1b80d66UL,
    0x2ba9aea433433595UL, 0x316cf9d5fcb20539UL,
};
static const unsigned long v_n0_30[1] = { 0x5eb401559f88d2a9UL };

/* Delegated-path vectors (num%4==0): generated with an independent
   big-integer REDC reference (a*b*R^-1 mod n, R = 2^(64*num), with
   n0 = -n[0]^-1 mod 2^64), same method that produced the scalar goldens
   above. num%8==0 routes to __bn_sqr8x_mont, num%4==0 (not %8) routes to
   __bn_mul4x_mont, and OPENSSL_armv8_rsa_neonized=1 routes any num%4==0 to
   the bn_mul8x_mont_neon body. */
static const unsigned long v_n8[8] = {
    0xec5cc94b768ce03fUL, 0xf15ec8b7204121e1UL, 0x2116b0eb4a45d09dUL, 0x968e7b38dcb65137UL,
    0x9452acf02e22d00aUL, 0xf1ac91b22b80579aUL, 0x28041696cf5543f2UL, 0xe25327ead09188ddUL,
};
static const unsigned long v_a8[8] = {
    0xd13e47c5d517e440UL, 0x5c64a5079746fa06UL, 0x06f4d938b98d8dfdUL, 0x39b6d4f7614ef915UL,
    0x2a3328bba61f355dUL, 0x3d12b15cc5180254UL, 0x38afca90f31b0d53UL, 0x1d7df3ab51c3de19UL,
};
static const unsigned long v_b8[8] = {
    0xe74ef7aca491c6d0UL, 0x248f059cd9272087UL, 0x96b57deafcb6cf25UL, 0x64225f55c2ca182eUL,
    0xfa2884303c87c2c6UL, 0x0313344bfe136fccUL, 0x47694913135c1ebfUL, 0xf7ec4aa3fd3d3e24UL,
};
static const unsigned long v_r8[8] = {
    0x93d6a1a2a156b82aUL, 0xaf03044d7ff37319UL, 0x965cc5be61077782UL, 0x6d2022ee94a6074dUL,
    0x9d3cb505d5057920UL, 0xf765256f9b412263UL, 0xcb22215ba16ab55fUL, 0xdaa51ff55f6a8496UL,
};
static const unsigned long v_n0_8[1] = {
    0xf2e507d82c00f041UL,
};
static const unsigned long v_n12[12] = {
    0xd6ce8b1a5916293dUL, 0x32d415730132a186UL, 0x40f2590af9f85dffUL, 0x506e497c7fb58325UL,
    0x46af52a93d2f20e2UL, 0xb55dd7a488d35e3dUL, 0xa2e8dff76e8e8cddUL, 0x0e4bad9d0e622b2aUL,
    0x908634d9f5aad858UL, 0xcbc7c6ad7441c251UL, 0xcd2237394280eaa9UL, 0x8eb4f1180ac948a1UL,
};
static const unsigned long v_a12[12] = {
    0xdba5540392060029UL, 0x0f479113147f855aUL, 0xaf649819ed4d71b9UL, 0x4c311b6b78cec817UL,
    0x6b994857035dde05UL, 0x608672ee53a249d9UL, 0xf3e11db35575d2b1UL, 0x77575e09c11fbd11UL,
    0x3ea0fe204ae19b28UL, 0x3fc0433d530631e3UL, 0x3c5befda68283684UL, 0xe589a5998a506f8fUL,
};
static const unsigned long v_b12[12] = {
    0x0eb5da10f2535e27UL, 0x78cacb09524e9a9cUL, 0xe5b2547e73169943UL, 0x05920c65854a6ae1UL,
    0xe78d11e893758ca0UL, 0xdfbb0eb97304f1b0UL, 0x566f835e8d542f68UL, 0x42d6eb6c5a424c43UL,
    0xc49c2c4f19562ea9UL, 0x03886cba10922d9dUL, 0xb622db92b727146aUL, 0x4525795fae062d85UL,
};
static const unsigned long v_r12[12] = {
    0x1bb9c033097ae60fUL, 0xe2b201e3416c3427UL, 0x086c65f9d5c4d64fUL, 0xd5cdff82877671a5UL,
    0x53b4ff454e762a23UL, 0xb208286db4488613UL, 0x0b9636549c8aeac3UL, 0xd468185736f112bcUL,
    0x18710d319a7df29cUL, 0x2daff924d17e71f6UL, 0xa11dc389706153f9UL, 0x84729384e8d5327bUL,
};
static const unsigned long v_n0_12[1] = {
    0xe17b7476375909ebUL,
};
static const unsigned long v_n16[16] = {
    0x6b6b0a5a986f7de7UL, 0xa23832ca83eac3d5UL, 0xc6881ce35c1ec47fUL, 0x02f2d5748b44beebUL,
    0x869caa0d747c6af0UL, 0x8a0c24f0e5499623UL, 0x4150a93723c18343UL, 0x1bff2ff26ef3a326UL,
    0xdf6bfe2b849c34eeUL, 0xb8145e1beefa424bUL, 0xb3d9b27fe2e145e5UL, 0xef24f5a866170d13UL,
    0x0ac6fa24e53ee14eUL, 0x7f6cab1e7cddcac5UL, 0xc90ca6c1bdf9debdUL, 0x88bb413ce68f0579UL,
};
static const unsigned long v_a16[16] = {
    0x95c3ae39ef3b865cUL, 0x20d65779a027dddcUL, 0x60e8cc6a83170b29UL, 0xad44cfeaca72d45dUL,
    0x0ebfe0f06448a070UL, 0x6a0d30ac8fced2ebUL, 0x4cabdcb795368d10UL, 0x97f6889915a7a4d3UL,
    0x127c7dcccc9ff2f4UL, 0x2c15ac79db72a7b1UL, 0x648a5985d614a032UL, 0x704132604d65e2ccUL,
    0x8a6ab6251f352270UL, 0x2dacb5e5e884ba65UL, 0xda8c48db83d44961UL, 0x0474e8ada13897a9UL,
};
static const unsigned long v_b16[16] = {
    0x677c64bfe3a59daaUL, 0x428087c8737bd488UL, 0x9e1985cd22e79f0bUL, 0x1ad70e496e9ba00aUL,
    0x81c5885f4f0a6dbaUL, 0xd2bb92f0831769ddUL, 0x3e71d93dd304f01eUL, 0x027465613cc688b3UL,
    0xd1e163ef28a92662UL, 0x826a9e43fae09132UL, 0x888572cdd95e5a73UL, 0xd1490d7b129072b1UL,
    0xf9e70ca4e5cf6f93UL, 0x2e75147a96b767b0UL, 0x339678c83176507cUL, 0x2ac9dc2a43dcbeb4UL,
};
static const unsigned long v_r16[16] = {
    0xaafc95d4d90a889bUL, 0xaaade272863cc92bUL, 0xb1ad147d5db91606UL, 0x7f7fddb1909ccacbUL,
    0x5a7fb7bf70abdffeUL, 0x374f77d1edb06f5fUL, 0x29b813b1674b3230UL, 0x619ae623e490fe78UL,
    0x44f70a99e7789099UL, 0xdb03a0c2f56c18cdUL, 0x959fc27d6f33484dUL, 0x2ac1cb35def41885UL,
    0x6e6f4e2960f9930aUL, 0x1a2256e92bba003cUL, 0x04451d58c4572d80UL, 0x1694f2e7196db889UL,
};
static const unsigned long v_n0_16[1] = {
    0xd0b3e6e8f29dba29UL,
};
static const unsigned long v_n24[24] = {
    0xa182a99a5508176bUL, 0x0b562826ad9514e3UL, 0xcebafa07dfc58180UL, 0x2c2b0fafa4593ec3UL,
    0x8fa69ca9b4de4b1fUL, 0x1912daf86584063dUL, 0xde034039f3b9096eUL, 0xd65226004d0cdc5fUL,
    0x5ceaad07bdf6b6cfUL, 0xc471f6e4586f3627UL, 0x39cf655ef0dedf8dUL, 0x9f161950b505051cUL,
    0x33bb4e1737e07ac5UL, 0x69c5d41eabc9df57UL, 0xa03cc77ae4194aefUL, 0x295477aab258d7f3UL,
    0x5d09d2d5162b8d9bUL, 0xeb4f4ff7bd631649UL, 0x4e977eb2fb51050cUL, 0x746129014d1f18c4UL,
    0x2e92967f718b9752UL, 0xad56d5c877e07d09UL, 0x8f1bed963cb376a4UL, 0xf7dd6fe14cfe0b15UL,
};
static const unsigned long v_a24[24] = {
    0xcf8a8a919de70ce9UL, 0x15c103e731790d6bUL, 0xf8ecfae4830dda45UL, 0x85e1b7533a7f37b5UL,
    0x533f0d7a2f2e77e2UL, 0xfc1f3aee30a78366UL, 0x3d9f7806b8249b61UL, 0x9671ebba826b8e96UL,
    0x873ca178eb5abce7UL, 0x1bdad19b542fe345UL, 0x41afe041e28808f6UL, 0x021af5769d708b49UL,
    0xfc6fd773b63255c9UL, 0xecdcd8c35ad77722UL, 0xa639bbc65c9adfbbUL, 0x2c058052781b30caUL,
    0x295556236674bc25UL, 0x94871163907779efUL, 0x6dacfe2c85560b85UL, 0x976c97a0ef23b237UL,
    0xf619cf374d5fab57UL, 0x3e6069ad2e81f496UL, 0x7aa5ec7910a4a1c8UL, 0xeb49e469c7621ae6UL,
};
static const unsigned long v_b24[24] = {
    0xb6e7339c082c858aUL, 0x5d9fa2a5ec89c92eUL, 0xdc0ddcb426d2b78bUL, 0x46abbf8e4438c575UL,
    0x1c7ef8fa1e78edd4UL, 0x146b48b9d02107c2UL, 0x34bda6d2280e30ecUL, 0x23d1781f54723d33UL,
    0xd6b864194dc95c7dUL, 0x88ada8f2150f73e4UL, 0x050afa171d622ff4UL, 0x151a1b8449367510UL,
    0x84f5e954ece5f891UL, 0x455dd7e898c99b32UL, 0x1c32f83af156fc75UL, 0x79b724b34d3eb04cUL,
    0x8bd7819494a1cacbUL, 0x4a9c038236d40e71UL, 0x9877d3c4d434d8b2UL, 0x5a3038381452f4d8UL,
    0x4ba11a2323aeefbbUL, 0x982c25c496dca414UL, 0xf5206b750d4f0310UL, 0x353b8b19549c4ec9UL,
};
static const unsigned long v_r24[24] = {
    0x1546ff4834eb8a17UL, 0x8217bf3e2983215bUL, 0x7c9efe048d3453beUL, 0xa37a5cf9b81cb52fUL,
    0x9a08238785febc8cUL, 0x212e48674d36aca2UL, 0x61fb49e9bba94e49UL, 0xcdbd711bcecfcaa4UL,
    0x3008556792f264d6UL, 0x2d8d2eb574cb03caUL, 0x236ff7efa8390fd3UL, 0x32e69d155bfd8c03UL,
    0xafa8945f17b3789fUL, 0xafdb581fca9588b1UL, 0xc752bb576bd4c345UL, 0xe69c9a7f7666bbacUL,
    0x7c239ac9794928b4UL, 0x928aa945a4f24e6eUL, 0xb5598c77f20ecc8bUL, 0xe937f442f1648510UL,
    0x7f3d8259dcb510c2UL, 0xa6d9b8ac684a51daUL, 0xef6de93148197ff1UL, 0x0c18976411a80147UL,
};
static const unsigned long v_n0_24[1] = {
    0xe370bcec1cdfa2bdUL,
};
static const unsigned long v_n128[128] = {
    0x805d47c1a9a4afbbUL, 0x3391cc1261e45c7fUL, 0x9af8128f2c58805dUL, 0xdff638629653c737UL,
    0x928ff9df22951461UL, 0x7f945983320f5f00UL, 0x70acd86b08a4f80aUL, 0xe7dfa69a263ea689UL,
    0x67e8e612f87ed7a3UL, 0xbd4ac7fe033da6d2UL, 0x4eaf92d7f66f569cUL, 0xc5c1e6ec4979d6cdUL,
    0x359c3b66854c5d50UL, 0xc9158148faeb05a1UL, 0x47dca2eba8ec3a9bUL, 0x439728d6fcdcad43UL,
    0x7a17c5d2fc011333UL, 0xa10ea8ae2bcecbb2UL, 0xfec08918121da8e0UL, 0xc316ba2bc61a8d86UL,
    0xcad1b3b2b5bad70cUL, 0x8705dd1f2dd29122UL, 0x153987eead538890UL, 0x6df194adee23c306UL,
    0x69d0db6ad00df500UL, 0x0698f5bc1f0bb48aUL, 0x29ea2e28aeb74ad5UL, 0x8e4a0dead4816c02UL,
    0xf3ec5284c2ed46d7UL, 0x50e3375209cb384aUL, 0xa1fcf66ca1b80563UL, 0x1ebd1953ac356294UL,
    0x5a3e10cdcc4801e7UL, 0xcbd2e71b3361480dUL, 0x34bbddca7f2353d0UL, 0x0f462bfb895ae6b6UL,
    0xb6f74eacd4793b68UL, 0x3517927ffc023d75UL, 0x4feed2e209152961UL, 0x27f97d78f32feb8cUL,
    0xc5a0d6230e597ce8UL, 0x0e6b0180b10b2beeUL, 0x6588e19b87b2b31aUL, 0x672249331f834847UL,
    0x9bf8a370af3f06f6UL, 0x7984c8527ebd3093UL, 0x89b65d02b4f3f870UL, 0xf690f8c1b3d4714cUL,
    0x50d498399e5fb0a5UL, 0xebf063af2a48731cUL, 0xfeaff37e59925aa9UL, 0x550388c5db9d88ebUL,
    0x856f1a17b280c53bUL, 0x8430cbc6cef219a5UL, 0xe8e9e2048fdfed4cUL, 0xb90646524f552ed6UL,
    0xe5002b9e22dabfaaUL, 0x1e3d3426a609e1b6UL, 0x0d1458245ad7f51dUL, 0x3ad4c1a480550e4bUL,
    0x621559949e73a5c3UL, 0xd66cb4ccc7c60184UL, 0x8df365a49f955be5UL, 0x6d65179d9cae246bUL,
    0xe73c9adaffc83a42UL, 0xb53b793ffea38252UL, 0x0a49759e628f3134UL, 0xca95e796a6804eeaUL,
    0x83d18c87c3dc06ffUL, 0xbcb4cb62ce10c674UL, 0x43bf9fd914091dd8UL, 0xcd7bfacef72ee8f5UL,
    0x1c89602726134773UL, 0x11649c56b2cf1bf0UL, 0xa41bf5ae338eafbcUL, 0xa2fe32e8699d9e04UL,
    0x01fffbf2fa6d08e5UL, 0x23a2ba5bda6c60d3UL, 0xe075accacaf4a30cUL, 0xdb85b96a9dae5461UL,
    0x1194cf4145fbb8ffUL, 0x2795f4ecbbd946f6UL, 0x5d302f8fd3d6e9ffUL, 0x0f38d49bdc39632bUL,
    0xd606faa0a955c97dUL, 0xe14452fc1af2d46eUL, 0x3cbdecdb488fc86dUL, 0xb2189c6b1a5982bfUL,
    0xd21627e4e942715dUL, 0x9bb498df173c3d21UL, 0x53e0439304158764UL, 0x2a031293b54825feUL,
    0x4d739817caf61a61UL, 0x863cffe2d3ecc8fdUL, 0xf8df33cfa67ca809UL, 0x907d15456e5a467dUL,
    0xec22ca59e8a4dcb0UL, 0x3c58489d5429b3e0UL, 0x383cf65fd33a7570UL, 0xc772e44e2f8c54e1UL,
    0x684a7b1a0d7ac693UL, 0xde1f528f43623e4cUL, 0x6166fb7148bde287UL, 0xb1b7b8d2b1fdb41fUL,
    0x99282c89088df75aUL, 0x9ed7483a5ba16d16UL, 0x97ec34d08a60e783UL, 0x2c658b6fc5254320UL,
    0xc52bbe1af2101cdeUL, 0xbcf093007dc8e2c4UL, 0x2d4b689facc409ddUL, 0x5d7d09e8d5813b70UL,
    0xdeb29f1493f2df81UL, 0xd68ba2c3efd7e6a2UL, 0x06324ce90ecbbd7eUL, 0x89d7dd899ae92d4aUL,
    0x7a4ef602da78d33aUL, 0x9aedd7974574e8cfUL, 0x0779b6814ace1410UL, 0xc0c9db6be48b9d19UL,
    0x7996db833927390bUL, 0x668abce70bebc5bfUL, 0xcec5aedf6e134e4bUL, 0x00b964343ba8bcb5UL,
    0xe7b7367ec8f5bfcaUL, 0x05b1a1692d10b86eUL, 0x466d5b05df935849UL, 0x8a9763433cc9af67UL,
};
static const unsigned long v_a128[128] = {
    0x526a549421e4cafcUL, 0x7179eb1484e5b571UL, 0x542d65175387e4f1UL, 0x78db5c96e0fe2fafUL,
    0xf314487df44432deUL, 0x6e3ed4a2ac31e392UL, 0x5955bb8e8781d531UL, 0xdd8899e7b1232e52UL,
    0x7b224132ca1c589cUL, 0xbaee7e6b5eb64f99UL, 0x5bd2b2c9972a3a16UL, 0x0d023eb3417e267aUL,
    0xe3fd5bf61302ac9eUL, 0xdce92050828a871cUL, 0xa402e752a2852bdcUL, 0x29419db08dfe49d8UL,
    0xa0fd3cafc2a78728UL, 0x4f68fca5b60dbd3aUL, 0x2bb5460544b5f9f2UL, 0x4c6cd5f99469378fUL,
    0xc5a79a27f26463cbUL, 0x34927b5630797ae2UL, 0xeb4fdca1e3e6c60bUL, 0x4712509a22145498UL,
    0x93be4b8caaac9a6fUL, 0x98f54c773991e165UL, 0x195a2cc63e2654e6UL, 0x3220088ba91692baUL,
    0x145dbf9c81658fb4UL, 0x176c8c2baea4d378UL, 0x1a75d7c5da5eda02UL, 0x2959d5c701e75470UL,
    0x43a0065cdd39a920UL, 0x81f5a170fc681bc6UL, 0x9e10b39aa089aec8UL, 0x59b364b80cb179f1UL,
    0xf408c9a7d2c71951UL, 0x49eaa6a5cac29552UL, 0xb04f528a11fdd402UL, 0xe6f3181a8c77bdcdUL,
    0x1ad3cad5fdc4bbf3UL, 0xb789d242b17dbdadUL, 0xa34857bd55a22e56UL, 0xfba0d3e0b37ea285UL,
    0x5a0a7a04bcecd142UL, 0x8ec03b19f1f30283UL, 0xb1395a59aeb58ad9UL, 0xe764305857624061UL,
    0x1ae55fe88334ab98UL, 0xd5af071ceab6014fUL, 0x675a3328ea9858d5UL, 0xbdc56e36e52e6aceUL,
    0x66cbcd76949326ffUL, 0x7511dd469314f7abUL, 0x3f4b933b34410623UL, 0xb61b096b9fefa574UL,
    0xba82f166bf2b1439UL, 0x8b39922e417930a5UL, 0x86182f6cc4a05946UL, 0xc0056f690191b1c7UL,
    0x63ed114d97c07aa5UL, 0x278b3ec40db3ee5eUL, 0x88e67673871aa5c6UL, 0x05f3957a21f0de0dUL,
    0x71b27731d57009cbUL, 0x9348b8ef7d0d59a3UL, 0xed1511d815c2a8b4UL, 0x650e73379964c1b4UL,
    0xe7341359eb2c2f5dUL, 0x59fb7c4ffbfd031aUL, 0xdfcac8a47d432149UL, 0xf6e9bd50e9b7704fUL,
    0x9c93c2b728965169UL, 0xc2a26502724791f3UL, 0x8f5d61bbcff0ef99UL, 0xe628f3abf204ddc3UL,
    0x726a824f8a140ce4UL, 0x5ecd42072e238df0UL, 0x375d5b3c423a244dUL, 0x2e37305232b537c9UL,
    0xdbdcc4b6f0135151UL, 0x5a9c1cc82f8d441fUL, 0x1b171646a8f5700dUL, 0xd67470120c39ef51UL,
    0xf84888d53119a530UL, 0x4056b4b6ff2f568eUL, 0x4ff2547c501f02c8UL, 0x832e644aa747436bUL,
    0x21f5a1eb7089622aUL, 0xd0cac650c7982be7UL, 0x7e910c99af9c08b7UL, 0x7ddf05f237f1e94bUL,
    0x3c4e2c58298b899fUL, 0x7742b90927e0f749UL, 0xa48807ee47ec68deUL, 0x06f154787c536eb9UL,
    0x61c3e7cb78ef1b46UL, 0x2555557155151846UL, 0x62097103ac51b700UL, 0x03474868ecc8c064UL,
    0x16633bad9db3b79eUL, 0x39af9c60e56f0008UL, 0x7ac7c4628bf9fc36UL, 0x22075d4f2bf2b42eUL,
    0x4b3e54f8e16bb447UL, 0xdd1b3f16477ab1abUL, 0x2031044a4b6a9303UL, 0x4354d66acaabb672UL,
    0x18e9e5620804c608UL, 0x6e53457abbe09cd1UL, 0xa41b2884186acf96UL, 0xf0175abc43d17fbdUL,
    0x10785a0811e7a7d3UL, 0x1d3222b14bd27aabUL, 0x027b9f35af32921fUL, 0xfbe720b4b7c551a9UL,
    0x01a4981e4bcbb807UL, 0x0b37228bb2d52d4bUL, 0x411f2f1e77a19eccUL, 0xc533308da1aa8b8dUL,
    0x7d0e550ed5083d8eUL, 0x0cbf746942b421d4UL, 0xc323c992b4d97b53UL, 0x63d751f757558a46UL,
    0x541445fb49b30b6dUL, 0x423e596588141448UL, 0x021a768385cc4880UL, 0xe826d93cbb345a98UL,
};
static const unsigned long v_b128[128] = {
    0xd04e7335eedb52efUL, 0xa5aea24f89e09343UL, 0xd8ffb6cef971f987UL, 0x2149bc5ca84c7b20UL,
    0x8532caa87ea59c25UL, 0x429f933183589c3aUL, 0xc1c44218e103b56fUL, 0xfd34e53efebe201fUL,
    0x8cbd92e8a974ec56UL, 0xe76955ddb5083fdeUL, 0x5b642dcd0d02cec5UL, 0xb63b60b54f759a42UL,
    0x58b618b53af530feUL, 0x795fb30e7487c396UL, 0xf132129bc7859dd3UL, 0x79479d9c9f2f40a8UL,
    0xbf01916e0aa69e6aUL, 0xee70a8d80b15cfa2UL, 0x57789701b987c840UL, 0x681b918e9ae37404UL,
    0x64b043b3259d714dUL, 0x4682880798d0581aUL, 0x607c199b2a3c270eUL, 0x0edbed17359e08d1UL,
    0x443d88efeebaf68cUL, 0xc74e4170ef7890d9UL, 0x80b4fda9e1fb2235UL, 0xeba7ddd76843804dUL,
    0xe5d6d07d14588f61UL, 0x03b6f4242c95f877UL, 0x6a857c4158c36297UL, 0x1daba59eab3ad1faUL,
    0xfc1792ba404e151fUL, 0x303520ce42ec6612UL, 0xab59928060232c0bUL, 0x63d61f2345c6285dUL,
    0x00d16f9d9ffe2bb3UL, 0x6de0c95d860a8ed4UL, 0x1d693caa350d8470UL, 0x8e713ba14f16a63bUL,
    0x5e9927ba3062f5eaUL, 0x01b6d38155dc35ffUL, 0x29f8b922cfa0e4c4UL, 0xc4d2d08e9c4ea812UL,
    0xf4df121471df1ba0UL, 0xd244d69d4a697624UL, 0x3e4306aa6c9cf5c3UL, 0xd487cb590aaf9d62UL,
    0x57a3b37bbab5d317UL, 0x68aac8ebfd331fd1UL, 0x00a54f2ff78a2d5aUL, 0xb1a1a604236faebcUL,
    0xcdd509c0aa3841ffUL, 0x765bb8e193791e8dUL, 0x7ed07626703ee58cUL, 0x685ac72f710c55d0UL,
    0x2683b548ae89129fUL, 0xba5f95f759fb9e26UL, 0x9d2986f0cdf3e0b7UL, 0x40817327cab62508UL,
    0x8efb2bfd053a25d5UL, 0xd22c4f3b06b3f13eUL, 0xed487e609504c9b4UL, 0xbb15d691a80e1c08UL,
    0x05811903883ca659UL, 0xdb705a83d28e8763UL, 0x61fa6442522e7b74UL, 0x9886b7990d7187fdUL,
    0xb505ed1a7656e31fUL, 0x625f91b1e2581096UL, 0xe2f3d08a5f1c68c7UL, 0xe74995c46f430faaUL,
    0x99005c1a8a1efd6cUL, 0xbdfcbe848f283e7dUL, 0x93a8b5a2138dde21UL, 0x9824b5a16a9a9433UL,
    0x7cf7a321d1077336UL, 0x5fbb34f1bf12feaeUL, 0x9e3204fa985d3945UL, 0xa61505a8aeb41cdcUL,
    0x127efc96cd82edeaUL, 0x1f20ee091ec12cf9UL, 0xf490017fdf651b82UL, 0xf1a1d703b0f67b25UL,
    0x34a367622227bebeUL, 0xe774dee926615d5dUL, 0x2adc06213a6cae2eUL, 0x97672a62efce1b86UL,
    0x12e8d80b9810ef76UL, 0xf6f3c6e480a09398UL, 0x1f57fdd0a1756a51UL, 0x3e1114e6817a349bUL,
    0x06a86c4150c6cdbfUL, 0x1c12cad6c0aea0c0UL, 0x0501fc431fbae07aUL, 0xbb190575a1ceed5eUL,
    0x147a55c88934f5e3UL, 0x327c0e875c792163UL, 0x9d7774589835cd6eUL, 0x573356c3655f0817UL,
    0xd90345cfa8de96dbUL, 0x4494d53feadeb66aUL, 0xd8015562b4bcf32fUL, 0x73fdcd8b70c9f2cfUL,
    0x327227757c5e6748UL, 0x8bedc858e312b425UL, 0x5cce2d05b051403aUL, 0xfd588c776f223645UL,
    0x902d5f9df41708f9UL, 0x9d82d5fc258d0584UL, 0x6f7b069be4178864UL, 0x119ba652c07b693dUL,
    0x0598496013709b7fUL, 0xb930dec15d1825e7UL, 0xda850535aece3965UL, 0x6dbd285b607d45baUL,
    0x583a6247a466b869UL, 0xd1eadcbf330a8da7UL, 0x668ff4ef986f5a93UL, 0xbcdbccc18289c11fUL,
    0x3339b10325f09a96UL, 0x9a43e4d901b2992eUL, 0xd318457fde17a98dUL, 0xce7b30564bd02de3UL,
    0xf0e66617b16528fdUL, 0x6e8f9d0d0297db30UL, 0x3fedf653a119798cUL, 0x67ecda3b50f3ece4UL,
};
static const unsigned long v_r128[128] = {
    0x449a082942ffd121UL, 0xa42ed89075878523UL, 0x559d802652d0259dUL, 0xe450bd9aca88fa54UL,
    0x3f17235e4a482691UL, 0xfefdbc928ffdc6ccUL, 0x69b174914ae4ef29UL, 0x01750e466f0e5f47UL,
    0x7a8d43855d167117UL, 0xce330dd2f67cfba7UL, 0x1716cbdc2b885729UL, 0xae5b8d4e4edcb0feUL,
    0xfc04e6618dd26e58UL, 0x8a00f1648206d185UL, 0xf0afb7e2d8a7b037UL, 0xabd82630aa2dc179UL,
    0x8eaf30aaaeff2391UL, 0x8f0970364f3317c7UL, 0xc9b61071bff1b186UL, 0x1a7eb415e6c45ba4UL,
    0xebe7e779f5e7ccd0UL, 0x1017e1478b834d2dUL, 0x2eec6d21c647fdb0UL, 0xa762c4cee40c742aUL,
    0x2030a8cac57764cfUL, 0xba7e09d0d32b1a59UL, 0x22df869e2b7bcecbUL, 0x2a5f95c9f96af848UL,
    0x0863b2817e27d88bUL, 0x170e44b77e10d8adUL, 0xfdba0142963a73caUL, 0xd08eb7ba1477a35aUL,
    0xa058fa56b7c8527fUL, 0x066122d6d9a04561UL, 0x4811b1c575f864a7UL, 0x97fb79a4ade167f0UL,
    0xd9ff82ebb83eeeb1UL, 0x65bf8ef5dacd23d6UL, 0x1461be19920ebc1eUL, 0xe4a3633f77e3c276UL,
    0x06f91646d72d37e6UL, 0x24f2b89b2d3ff167UL, 0xe4f46a908503498fUL, 0x5ff5f288d4eab6b1UL,
    0x1a49419bf8dba785UL, 0x1ea1908af1a30b22UL, 0x24fcf3cf36ecd4f8UL, 0xb737255f1621ac2aUL,
    0x291cd473a2e1503eUL, 0x03667927b9acf22eUL, 0x3e4cabc6129bbf8aUL, 0xf08673c896dff15fUL,
    0x7f8cf004a5cd4b00UL, 0x15d0f67fb8064844UL, 0x83269f9d0464e798UL, 0x3ec1a08ced110143UL,
    0xc42d9a253aeac4beUL, 0x8b2e79fc1f99a015UL, 0x4375bfda02148a5cUL, 0x6d9b92af94c7d653UL,
    0xa82d880b0678b589UL, 0x6f41eb9f36a3908bUL, 0xac76265b73520b70UL, 0x5d9605276e977128UL,
    0x62f346efee048dbdUL, 0xed22bb43956863d9UL, 0x9d6e6e63f52fdb67UL, 0xee0fc97f2f31b80eUL,
    0xfa235217e1f029d4UL, 0x2883be646eae05a6UL, 0x6ba1cb2e326adaecUL, 0xe6f051813fed2789UL,
    0xe5e9099608f52106UL, 0x4195cec147bfad9fUL, 0xee1f5196208dff04UL, 0x164ae94aabdc14edUL,
    0x817569eb577f6cb5UL, 0x3fdfb35085f7a83fUL, 0x1bcab8328ee6574eUL, 0xb7478171b4558797UL,
    0xb42ed36e6076ceffUL, 0x65e1cd21d55ebb54UL, 0x52323af42ba1fb4bUL, 0x5e98fb0c12c9a11eUL,
    0x97c15d2c4a1a470fUL, 0xd45ae41945941819UL, 0x1fb9547cd514b2daUL, 0x79ff2757ade2f980UL,
    0x07aa6b65de22a0a3UL, 0x810be7a8ead1b357UL, 0x6cb31b6aed3e6876UL, 0x30011cb648f7fa77UL,
    0x5e81f1a3f24d9697UL, 0xf6aa5de920a7e4faUL, 0x979b7568288ceef9UL, 0x784f6d05e609f167UL,
    0x07c00dec441e1ecbUL, 0x7ed5caead96a71c0UL, 0xaae568e639e59243UL, 0xe35c878afeebf001UL,
    0x631bb9ad2b185a0cUL, 0x8d39be2ce1be32cdUL, 0xfac3984f50a3cba3UL, 0x799f932823aa8ea2UL,
    0xfc507a04689d1707UL, 0xed0bd49fdcc28472UL, 0xdce50c350b871339UL, 0x902e00b60f5cc5dcUL,
    0x0d3fd9796f7e8b32UL, 0xfd3a85cd23d1e15fUL, 0xdfd2b6fada1e22d9UL, 0x7bccd1f38092246bUL,
    0x8b7e842359f6457eUL, 0x143086d2f8218c2fUL, 0x20828a215719b422UL, 0xd4797a35a45f5f6bUL,
    0x09c1e4bde7ad12b9UL, 0x733545bc533daff8UL, 0x4d44d2c028e2b855UL, 0xb0442c89bd216ca2UL,
    0x59acc69e586e99cfUL, 0xd89edaa4fe44558eUL, 0xe7f12dbfb4439c62UL, 0x1aae19069dc071fdUL,
    0x2e5fb8cecd1dbf9dUL, 0xa83a8737dc3323abUL, 0x5a39bee9b907f1b6UL, 0x547db0e228e77f23UL,
};
static const unsigned long v_n0_128[1] = {
    0xa60b33abe8a7428dUL,
};
static int check(const char *what, const unsigned long *got, const unsigned long *want, int num) {
    if (memcmp(got, want, num * sizeof(unsigned long))) {
        printf("%s MISMATCH\n  got :", what);
        for (int i = num - 1; i >= 0; i--) printf(" %016lx", got[i]);
        printf("\n  want:");
        for (int i = num - 1; i >= 0; i--) printf(" %016lx", want[i]);
        printf("\n");
        return 0;
    }
    return 1;
}
static void run(const char *what, const unsigned long *a, const unsigned long *b,
                const unsigned long *n, const unsigned long *n0, const unsigned long *r,
                int num) {
    unsigned long out[136];
    memset(out, 0xAA, sizeof(out));
    bn_mul_mont(out, a, b, n, n0, num);
    if (!check(what, out, r, num)) {
        printf("FAILED at %s\n", what);
        exit(1);
    }
}
extern unsigned int OPENSSL_armv8_rsa_neonized;
int main(void) {
    unsigned long out[136];

    OPENSSL_armv8_rsa_neonized = 0;

    run("scalar 6-word", v_a6, v_b6, v_n6, v_n0_6, v_r6, 6);
    run("scalar 30-word", v_a30, v_b30, v_n30, v_n0_30, v_r30, 30);

    /* num%8==0 -> the dispatcher CALLS __bn_sqr8x_mont (6-arg delegation) */
    run("__bn_sqr8x_mont 8-word", v_a8, v_b8, v_n8, v_n0_8, v_r8, 8);
    run("__bn_sqr8x_mont 16-word", v_a16, v_b16, v_n16, v_n0_16, v_r16, 16);
    run("__bn_sqr8x_mont 24-word", v_a24, v_b24, v_n24, v_n0_24, v_r24, 24);
    run("__bn_sqr8x_mont 128-word", v_a128, v_b128, v_n128, v_n0_128, v_r128, 128);

    /* num%4==0 (not %8) -> the dispatcher CALLS __bn_mul4x_mont */
    run("__bn_mul4x_mont 12-word", v_a12, v_b12, v_n12, v_n0_12, v_r12, 12);

    /* OPENSSL_armv8_rsa_neonized=1 + num%4==0 -> the dispatcher CALLS
       bn_mul8x_mont_neon (the 6-arg delegation into the NEON body) */
    OPENSSL_armv8_rsa_neonized = 1;
    run("bn_mul8x_mont_neon 8-word", v_a8, v_b8, v_n8, v_n0_8, v_r8, 8);
    run("bn_mul8x_mont_neon 12-word", v_a12, v_b12, v_n12, v_n0_12, v_r12, 12);
    run("bn_mul8x_mont_neon 128-word", v_a128, v_b128, v_n128, v_n0_128, v_r128, 128);
    OPENSSL_armv8_rsa_neonized = 0;

    printf("bn_mul_mont ok\n");
    return 0;
}
