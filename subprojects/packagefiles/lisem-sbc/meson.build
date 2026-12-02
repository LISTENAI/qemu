project('sbc', 'c', version: '2.1', license: 'LGPL-2.1-or-later',
        default_options: ['warning_level=1'])
conf = configuration_data()
conf.set('SBC_BYTE_ORDER', host_machine.endian() == 'little' ? 1234 : 4321)
configure_file(input: 'config.h.in', output: 'config.h', configuration: conf)
sources = files('sbc/sbc.c', 'sbc/sbc_primitives.c',
                'sbc/sbc_primitives_sse.c', 'sbc/sbc_primitives_mmx.c',
                'sbc/sbc_primitives_iwmmxt.c', 'sbc/sbc_primitives_neon.c',
                'sbc/sbc_primitives_armv6.c')
sbc_library = static_library('sbc', sources, c_args: ['-DHAVE_CONFIG_H'],
                            include_directories: include_directories('.'),
                            install: false)
sbc_dep = declare_dependency(link_with: sbc_library,
                             include_directories: include_directories('.'))
