# Cisma OS - terminal sem pegadinhas para quem esta chegando (carregado por shells de login).
# 1) comandos de administrador (ip, fdisk, update-grub...) vivem em /sbin e /usr/sbin, que o Debian
#    deixa FORA do PATH de usuario comum: o resultado e "comando nao encontrado" mesmo com sudo.
case ":${PATH}:" in
    *:/usr/sbin:*) ;;
    *) PATH="${PATH}:/usr/local/sbin:/usr/sbin:/sbin" ;;
esac
export PATH

# 2) "comando nao encontrado" que ajuda em vez de so reclamar (so no bash interativo)
if [ -n "${BASH_VERSION:-}" ]; then
    case $- in
    *i*)
        command_not_found_handle() {
            local c="$1"
            if [ -x "/usr/sbin/$c" ] || [ -x "/sbin/$c" ] || [ -x "/usr/local/sbin/$c" ]; then
                echo "$c: esse e um comando de administrador. Tente com sudo:  sudo $c" >&2
            else
                echo "$c: comando nao encontrado." >&2
                echo "  Se for um programa, procure na Loja de Aplicativos (cisma-store)" >&2
                echo "  ou no terminal:  apt search $c" >&2
                echo "  Se algo quebrou, abra \"Reparar o Cisma OS\" no menu (cisma-repair)." >&2
            fi
            return 127
        }
        ;;
    esac
fi
