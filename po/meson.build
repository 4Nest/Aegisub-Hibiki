i18n = import('i18n')
msgfmt_prog = find_program('msgfmt', required: false)

if msgfmt_prog.found()
    i18n.gettext('aegisub',
                 args: [
                    '-k_', '-kSTR_MENU', '-kSTR_DISP', '-kSTR_HELP', '-kCOMMAND_GROUP:5,',
                    '-kfmt_tl', '-kfmt_plural:2,3',
                    '--sort-by-file'
                 ],
                 install_dir: localedir)
else
    # Fallback pure-Python GNU gettext .mo compiler so Windows builds always ship up-to-date locales
    fs_po = import('fs')
    compile_po = find_program(meson.project_source_root() / 'tools/compile-po.py')
    linguas_text = fs_po.read('LINGUAS').strip()
    po_targets = []
    foreach lang : linguas_text.split('\n')
        lang_s = lang.strip()
        if lang_s != '' and not lang_s.startswith('#') and fs_po.is_file(lang_s + '.po')
            po_targets += custom_target(
                'mo_' + lang_s.replace('@', '_'),
                command: [
                    compile_po,
                    '@INPUT@',
                    '@OUTPUT@',
                    meson.project_build_root() / 'locale' / lang_s / 'LC_MESSAGES' / 'aegisub.mo',
                ],
                input: files(lang_s + '.po'),
                output: lang_s + '.aegisub.mo',
                build_by_default: true,
                install: true,
                install_dir: localedir / lang_s / 'LC_MESSAGES',
            )
        endif
    endforeach
endif
