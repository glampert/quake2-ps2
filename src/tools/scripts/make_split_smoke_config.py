#!/usr/bin/env python3
"""Write a disposable production-ELF split-screen smoke config (never use a real save card).

Copy the normal baseq2 data directory to a test staging directory, replace ONLY
that staging config.cfg, then run make_iso.py with the normal release ELF.
Boot on a separate PCSX2 profile with a newly formatted VMC. Read the console
log for the expected markers and any Sys_Error. These are map-load smokes, not
objective completion. The normal distribution config must not contain aliases.
"""
import argparse
from pathlib import Path

MAPS = ('base1 base2 base3 train bunk1 ware1 ware2 jail1 jail2 jail3 jail4 '
        'jail5 security mintro mine1 mine2 mine3 mine4 fact1 fact3 fact2 '
        'power1 power2 cool1 waste1 waste2 waste3 biggun hangar1 hangar2 space '
        'lab boss1 city1 city2 city3 strike command boss2').split()


def make_config(mode):
    start = ('killserver;set deathmatch 0;set coop 1;set maxclients 2; '
             'set ps2_splitcoop 1;map base1;')
    aliases = {
        'w10': 'wait;wait;wait;wait;wait;wait;wait;wait;wait;wait',
        'w100': 'w10;w10;w10;w10;w10;w10;w10;w10;w10;w10',
    }
    if mode == 'campaign':
        aliases['d1'] = start + 'cm0'
        for i, name in enumerate(MAPS):
            tail = ('gamemap ' + MAPS[i+1] + ';cm' + str(i+1)
                    if i+1 < len(MAPS) else 'echo SPLITCAMPAIGN_COMPLETE')
            aliases['cm'+str(i)] = 'w100;status;echo SPLITCAMPAIGN_' + name + ';' + tail
    elif mode == 'pal':
        aliases['d1'] = start + 'pal1'
        aliases['pal1'] = 'w100;w100;status;clear;screenshot normal_pal512;echo SPLITPAL_COMPLETE'
    else:
        aliases['d1'] = start + 'qa1b'
        aliases['qa1b'] = 'w100;w100;status;clear;screenshot normal_base1;echo SPLITNORMAL_BASE1;qa2'
        aliases['qa2'] = 'gamemap base2;w100;w100;status;clear;screenshot normal_base2;echo SPLITNORMAL_BASE2;qa2b'
        aliases['qa2b'] = 'gamemap base3;w100;w100;status;echo SPLITNORMAL_BASE3;qa3'
        aliases['qa3'] = 'gamemap jail3;w100;w100;status;echo SPLITNORMAL_JAIL3;qa3b'
        aliases['qa3b'] = 'gamemap command;w100;w100;status;echo SPLITNORMAL_COMMAND;qa4'
        aliases['qa4'] = 'gamemap city3;w100;w100;status;clear;screenshot normal_city3;echo SPLITNORMAL_CITY3;qa4b'
        aliases['qa4b'] = 'save save7;w100;load save7;w100;w100;status;echo SPLITNORMAL_RESTORED;qa5'
        aliases['qa5'] = 'gamemap boss2;w100;w100;status;clear;screenshot normal_boss2;echo SPLITNORMAL_COMPLETE'
    aliases['d2'] = 'echo skip attract demo'
    assert all(len(value) < 120 for value in aliases.values()), 'MAX_TOKEN_CHARS'
    settings = {'developer': 0, 'timedemo': 1, 'cl_maxfps': 1000,
                'con_notifytime': 0, 'ps2_logfile': 1}
    if mode == 'pal':
        settings.update(ps2_video_mode='pal', ps2_fb_width=512,
                        ps2_fb_height=0, ps2_fb_16bit=1)
    return '\n'.join([*(f'alias {k} "{v}"' for k,v in aliases.items()),
                      *(f'set {k} "{v}"' for k,v in settings.items())]) + '\n'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mode', choices=['normal','campaign','pal'], default='normal')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    # Refuse to overwrite any existing config, including a real install.
    with args.output.open('x', encoding='utf-8') as out:
        out.write(make_config(args.mode))
