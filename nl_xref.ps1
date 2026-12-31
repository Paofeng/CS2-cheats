param([Parameter(ValueFromRemainingArguments=$true)][string[]]$strs)
$code=@'
using System;using System.Text;
public static class NLXr{
 public static string Run(byte[] b,string[] strs){
  var sb=new StringBuilder(); int pe=BitConverter.ToInt32(b,0x3C); int ns=BitConverter.ToUInt16(b,pe+6); int os=BitConverter.ToUInt16(b,pe+20); int st=pe+24+os;
  var va=new int[ns]; var vs=new int[ns]; var raw=new int[ns]; var rs=new int[ns]; var nm=new string[ns];
  for(int i=0;i<ns;i++){int o=st+40*i; nm[i]=Encoding.ASCII.GetString(b,o,8).TrimEnd('\0'); vs[i]=BitConverter.ToInt32(b,o+8); va[i]=BitConverter.ToInt32(b,o+12); rs[i]=BitConverter.ToInt32(b,o+16); raw[i]=BitConverter.ToInt32(b,o+20);}
  string asc=Encoding.GetEncoding(28591).GetString(b);
  foreach(string s in strs){
   int off=asc.IndexOf(s,StringComparison.Ordinal); if(off<0){sb.AppendLine("not found "+s);continue;}
   int rv=-1; for(int i=0;i<ns;i++) if(off>=raw[i]&&off<raw[i]+rs[i]){rv=va[i]+(off-raw[i]);break;}
   sb.AppendLine("STR rva=0x"+rv.ToString("X")+" ["+s.Substring(0,Math.Min(24,s.Length))+"]");
   int hits=0;
   for(int si=0;si<ns;si++){
    int len=Math.Min(rs[si],b.Length-raw[si]);
    for(int j=raw[si];j<raw[si]+len-6;j++){
     byte p=b[j]; if(p!=0x8D&&p!=0x8B&&p!=0x89&&p!=0x3B&&p!=0x39&&p!=0xFF&&p!=0x0F)continue;
     if((b[j+1]&0xC7)!=0x05)continue;
     long r=(long)va[si]+(j-raw[si])+6+BitConverter.ToInt32(b,j+2);
     if(r==rv){sb.AppendLine("  xref sec="+nm[si]+" rva=0x"+((long)va[si]+(j-raw[si])-1).ToString("X")); if(++hits>15)break;}
    }
   }
   if(hits==0)sb.AppendLine("  (none)");
  }
  return sb.ToString();
 }
}
'@
Add-Type -TypeDefinition $code
$b=[IO.File]::ReadAllBytes('C:\Users\Lenovo\Downloads\neverlose.dll')
[NLXr]::Run($b,$strs)
