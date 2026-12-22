"""Map local symbols from the unstripped DJGPP link onto the stripped EXE."""
import re


def symbols(path):
    public, local, section = {}, {}, {}
    for line in (path/'link.map').read_text().splitlines():
        m = re.fullmatch(r'\s+0x([0-9a-f]+)\s+([\w.]+)\s*', line)
        if m:
            public[m[2].split('.lto_priv.')[0]] = int(m[1], 16)
    if not (path/'symbols.txt').exists():
        return public
    for line in (path/'symbols.txt').read_text().splitlines():
        m = re.fullmatch(r'([0-9a-f]+) ([tTdDbB]) _([\w.]+)', line)
        if m:
            name = re.sub(r'^_ZL\d+(OPL3EMU_)', r'\1', m[3].split('.lto_priv.')[0])
            local[name], section[name] = int(m[1], 16), m[2].lower()
    delta = {k: public[v]-local[v] for k, v in
             [('t','OPL3EMU_Init'), ('d','MAIN_Options'), ('b','MAIN_SbemuExtFun')]}
    sym = {k: v+delta[section[k]] for k,v in local.items()}
    for name in ('SBEMU_Init','VDMA_GetCounter','HDPMIPT_Install_IOPortTrap',
                 'QEMM_Install_IOPortTrap','tsfrenderer','malloc','sbrk'):
        assert public[name] == sym[name], name
    # LTO can make these local after unrelated changes in another file.
    for name in ('aui','MAIN_Interrupt.part.0','MAIN_InvokeIRQ'):
        assert name in sym and public.get(name,sym[name]) == sym[name], name
    sym.update(public)
    return sym
