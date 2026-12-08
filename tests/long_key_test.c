/* long_key_test.c -- keys >35 chars are hashed to a short deterministic form. */
#include <stdio.h>
#include <string.h>
#include "ads.h"
static int fails;
#define CHECK(c,m) do{ if(!(c)){printf("[FAIL] %s\n",m);fails++;} else printf("[OK] %s\n",m);}while(0)
static void snd(const char*k,const char*v){ ADS_Send(995020,2,1,0,0,"SET","f","string",k,v,(uint32_t)strlen(v)+1); }
int main(void){
  if(ADS_Create(995020,ADS_MODE_DYNAMIC,0)!=ADS_OK){puts("[FAIL] create");return 1;}
  char k35[36],k36[37]; memset(k35,'a',35);k35[35]=0; memset(k36,'a',36);k36[36]=0;
  char la[80],lb[80]; memset(la,'x',70);la[70]=0; memcpy(lb,la,71); lb[69]='y'; /* differ only at char 69 */
  ADSMessage m;
  snd(k35,"v35"); CHECK(ADS_ReceiveByKey(995020,k35,&m)==ADS_OK && !strcmp(m.key,k35),"35-char key unchanged"); ADS_FreeMessage(&m);
  snd(k36,"v36"); CHECK(ADS_ReceiveByKey(995020,k36,&m)==ADS_OK && !strcmp((char*)m.value,"v36") && strlen(m.key)==35 && m.key[18]=='~',"36-char key found by full name, stored short"); ADS_FreeMessage(&m);
  snd(la,"A"); snd(lb,"B");
  CHECK(ADS_PeekByKey(995020,la,&m)==ADS_OK && !strcmp((char*)m.value,"A"),"long key A -> A"); ADS_FreeMessage(&m);
  CHECK(ADS_PeekByKey(995020,lb,&m)==ADS_OK && !strcmp((char*)m.value,"B"),"long key B (differs only at char 69) -> B, no collision"); ADS_FreeMessage(&m);
  CHECK(ADS_ReceiveByKey(995020,la,&m)==ADS_OK,"receive A"); ADS_FreeMessage(&m);
  CHECK(ADS_ReceiveByKey(995020,la,&m)!=ADS_OK,"A gone, B still there"); CHECK(ADS_ReceiveByKey(995020,lb,&m)==ADS_OK,"receive B"); ADS_FreeMessage(&m);
  { char buf[36]; snd(la,"Z"); ADS_PeekByKey(995020,la,&m);
    CHECK(!strcmp(m.key,ADS_ShortenKey(la,buf)),"ADS_ShortenKey matches what Send stored"); ADS_FreeMessage(&m);
    CHECK(!strcmp(ADS_ShortenKey("short",buf),"short"),"ADS_ShortenKey leaves short keys alone");
    CHECK(ADS_ShortenKey(k36,buf)==buf && strlen(buf)==35,"ADS_ShortenKey 36-char -> 35"); }
  ADS_Destroy(995020); return fails!=0; }
