// New3DS integration additions by Kevin Boggs.
using System;
using System.IO;
using System.Text;
using System.Collections.Generic;
using HaloSetup;
#if LEGACY
using Token = HaloSetup.CancellationToken;
#else
using Token = System.Threading.CancellationToken;
#endif
// Kevin Boggs: RevisionTests
static class RevisionTests
{
    // Kevin Boggs: Run
    public static void Run(string parent)
    {
        string root=Path.Combine(parent,"revisions");Directory.CreateDirectory(root);
        byte[] data=new byte[4096];Encoding.ASCII.GetBytes("daeh").CopyTo(data,0);Encoding.ASCII.GetBytes("toof").CopyTo(data,2044);
        BitConverter.GetBytes(5u).CopyTo(data,4);BitConverter.GetBytes(4096u).CopyTo(data,8);
        BitConverter.GetBytes(2048u).CopyTo(data,16);BitConverter.GetBytes(2048u).CopyTo(data,20);
        Encoding.ASCII.GetBytes("ui").CopyTo(data,32);Encoding.ASCII.GetBytes("different-build").CopyTo(data,64);
        for(int i=2048;i<data.Length;i++)data[i]=0xab;
        var row=new MapInfo("Test",4096,"",0,"",new Dictionary<string,string>());
        string source=Path.Combine(root,"ui.map"),target=Path.Combine(root,"expanded.map");File.WriteAllBytes(source,data);
        Installer.PrepareMap(SourceEntry.FromFile(source),target,"ui",row,default(Token),delegate(double p){});
        if(Data.HashFile(target)!=Data.Hash(data))throw new Exception("Different revision expanded copy changed");
        if(Data.DiscWarning(source,default(Token),delegate(string s){}).Length==0)throw new Exception("Unrecognized image lacks warning");
        byte[] compressed=Convert.FromBase64String("eJxbvXoUjIJRMApGwSgYBSMNAAD0zVhM");
        using(var f=new FileStream(source,FileMode.Create)){f.Write(data,0,2048);f.Write(compressed,0,compressed.Length);}
        File.Delete(target);Installer.PrepareMap(SourceEntry.FromFile(source),target,"ui",row,default(Token),delegate(double p){});
        if(Data.HashFile(target)!=Data.Hash(data))throw new Exception("Different revision decompression changed");
        // A header claiming less output must stop the decoder, not overrun the destination.
        data[8]=0;data[9]=12;data[20]=0;data[21]=4;
        using(var f=new FileStream(source,FileMode.Create)){f.Write(data,0,2048);f.Write(compressed,0,compressed.Length);}
        File.Delete(target);bool rejected=false;
        try {Installer.PrepareMap(SourceEntry.FromFile(source),target,"ui",row,default(Token),delegate(double p){});} catch(SetupException){rejected=true;}
        if(!rejected)throw new Exception("Oversized expansion accepted");
        // A wrapped retail game and a bonus demo can both contain ui.map.
        byte[] image = new byte[40 * 2048];
        byte[] magic = Encoding.ASCII.GetBytes("MICROSOFT*XBOX*MEDIA");
        magic.CopyTo(image, 0x10000); magic.CopyTo(image, 0x107ec);
        BitConverter.GetBytes(33u).CopyTo(image, 0x10014);
        BitConverter.GetBytes(2048u).CopyTo(image, 0x10018);
        string[] names = { "game", "demo", "maps", "default.xbe", "ui.map", "ui.map", "bloodgulch.map" };
        int[] offsets = { 33*2048, 33*2048+32, 34*2048, 34*2048+32, 35*2048, 36*2048, 36*2048+32 };
        int[] sectors = { 34, 35, 36, 37, 38, 39, 39 };
        for (int i = 0; i < names.Length; i++)
        {
            int start = offsets[i];
            bool directory = i < 3;
            if (i == 0 || i == 2 || i == 5) image[start+2] = 8;
            BitConverter.GetBytes(sectors[i]).CopyTo(image, start+4);
            BitConverter.GetBytes(directory ? 2048 : 1).CopyTo(image, start+8);
            image[start+12] = (byte)(directory ? 16 : 0);
            image[start+13] = (byte)names[i].Length;
            Encoding.ASCII.GetBytes(names[i]).CopyTo(image, start+14);
        }
        string iso = Path.Combine(root, "wrapped.iso");
        File.WriteAllBytes(iso, image);
        var entries = Sources.Discover(iso);
        if (entries["ui.map"].Offset != 39*2048 || entries["default.xbe"].Offset != 37*2048)
            throw new Exception("Selected the wrong game or executable in a repacked image");
        Console.WriteLine("PASS repacked Xbox image with bonus demo and adjacent executable");
        Console.WriteLine("PASS other revision expanded/compressed maps, warning and expansion bounds");
    }
}
