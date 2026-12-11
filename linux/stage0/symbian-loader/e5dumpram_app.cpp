// Nokia E5-00: copies the whole RAM (256 mb from 0x10000000) to E:\e5ram.bin
// with the ReadPhys control of e5boot_ldd.cpp (plain RAM reads, nothing
// else), to analyse symbian + the modem software (ISASW, PA_SWD) offline.
// progress in E:\e5dump.log. a block that cannot be read is written as zeros
#include <e32std.h>
#include <f32file.h>
#include "runblob.h"

_LIT(KLog, "E:\\e5dump.log");
_LIT(KBin, "E:\\e5ram.bin");
const TUint32 KPhys=0x10000000u;
const TUint32 KLen=0x0fff0000u; // not the last 64 kb above the secure message pool (never mapped by symbian)
const TUint32 KStep=0x8000u;

static void L(RFs& fs, const TDesC8& m){
	RFile f; TInt r=f.Open(fs, KLog, EFileWrite);
	if(r==KErrNotFound){r=f.Create(fs, KLog, EFileWrite);}
	if(r!=KErrNone){return;}
	TInt p=0; f.Seek(ESeekEnd, p); f.Write(m); f.Flush(); f.Close();
}

GLDEF_C TInt E32Main(){
	RFs fs;
	if(fs.Connect()!=KErrNone){return KErrGeneral;}
	TBuf8<96> b;
	b.Copy(_L8("e5dump\n")); L(fs, b);
	User::FreeLogicalDevice(KRunBlobName);
	TInt rLoad=User::LoadLogicalDevice(KRunBlobLdd);
	b.Format(_L8("Load=%d\n"), rLoad); L(fs, b);
	if(rLoad==KErrNone || rLoad==KErrAlreadyExists){
		RRunBlob dev;
		if(dev.Open()==KErrNone){
			RFile out;
			TInt ro=out.Replace(fs, KBin, EFileWrite);
			b.Format(_L8("Replace=%d\n"), ro); L(fs, b);
			if(ro==KErrNone){
				TUint8* mem=(TUint8*)User::Alloc(KStep);
				if(mem){
					TInt bad=0, werr=0;
					for(TUint32 off=0; off<KLen; off+=KStep){
						TPtr8 buf(mem, 0, KStep);
						TInt r=dev.ReadPhys(KPhys+off, buf);
						if(r!=KErrNone || buf.Length()!=(TInt)KStep){
							if(bad<16){b.Format(_L8("ReadPhys@%x=%d\n"), KPhys+off, r); L(fs, b);}
							bad++;
							buf.SetLength(KStep); buf.FillZ();
						}
						TInt w=out.Write(buf);
						if(w!=KErrNone){b.Format(_L8("Write@%x=%d\n"), off, w); L(fs, b); werr=w; break;}
						if((off&0x7fffffu)==0){out.Flush(); b.Format(_L8("at %x bad=%d\n"), KPhys+off, bad); L(fs, b);}
					}
					b.Format(_L8("done bad=%d werr=%d\n"), bad, werr); L(fs, b);
					User::Free(mem);
				}
				out.Flush(); out.Close();
			}
			dev.Close();
		}
	}
	fs.RSessionBase::Close(); // RFs::Close is not exported by the 9.3 efsrv
	return KErrNone;
}
