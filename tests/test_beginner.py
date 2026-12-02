# -*- coding: utf-8 -*-
"""Testes dos recursos para iniciantes: reparo sem terminal, ponto de restauração antes de atualizar,
Flathub na Loja, terminal sem pegadinhas, instalador com sudo e as promessas de privacidade.
Sem root e sem rede.   Rode: python3 -m unittest discover -s tests"""
import ast
import glob
import os
import re
import shutil
import stat
import subprocess
import tempfile
import time
import unittest

ROOT = os.path.join(os.path.dirname(__file__), "..")
PKG = os.path.join(ROOT, "pkg", "cisma-os-base", "root")
LIB = os.path.join(PKG, "usr", "lib", "cisma-os")
SNAP = os.path.join(LIB, "pre-upgrade-snapshot")
REPAIR = os.path.join(LIB, "repair-helper")
APT = os.path.join(LIB, "apt-helper")
PROFILE = os.path.join(PKG, "etc", "profile.d", "cisma-shell.sh")
STORE = os.path.join(PKG, "usr", "bin", "cisma-store")
POSTINST = os.path.join(ROOT, "pkg", "cisma-os-base", "postinst")
CONTROL = os.path.join(ROOT, "pkg", "cisma-os-base", "control")
LISTS = os.path.join(ROOT, "config", "package-lists")
BASH = shutil.which("bash") or "/bin/bash"


def fake_bin(d, name, body):
    p = os.path.join(d, name)
    with open(p, "w") as f:
        f.write("#!/bin/bash\n" + body + "\n")
    os.chmod(p, 0o755)


class SnapshotTests(unittest.TestCase):
    KERNEL = "VERSION 3\nlinux-image-6.12.0-amd64 - - < 6.12.1 /var/cache/apt/archives/linux-image-6.12.1_amd64.deb\n"

    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.d = self.t.name
        fake_bin(self.d, "timeshift", 'echo "$@" >> "%s/calls"' % self.d)
        self.conf = os.path.join(self.d, "timeshift.json")
        with open(self.conf, "w") as f:
            f.write('{\n  "backup_device_uuid" : "1234-abcd"\n}\n')
        self.cmdline = os.path.join(self.d, "cmdline")
        with open(self.cmdline, "w") as f:
            f.write("BOOT_IMAGE=/vmlinuz root=/dev/sda2 quiet\n")
        self.stamp = os.path.join(self.d, "stamp")

    def tearDown(self):
        self.t.cleanup()

    def run_snap(self, stdin, **over):
        env = {"PATH": self.d + ":/usr/bin:/bin", "CISMA_SNAP_CONF": self.conf, "CISMA_SNAP_STAMP": self.stamp,
               "CISMA_SNAP_CMDLINE": self.cmdline, "CISMA_SNAP_FREE_KB": "99999999"}
        env.update(over)
        r = subprocess.run(["bash", SNAP], input=stdin, capture_output=True, text=True, env=env, timeout=30)
        calls = os.path.join(self.d, "calls")
        return r, (open(calls).read() if os.path.exists(calls) else "")

    def test_kernel_cria_ponto_de_restauracao(self):
        r, calls = self.run_snap(self.KERNEL)
        self.assertEqual(r.returncode, 0)
        self.assertIn("--create", calls)
        self.assertTrue(os.path.exists(self.stamp))

    def test_pacote_comum_nao_cria(self):
        r, calls = self.run_snap("VERSION 3\nvlc - - < 3.0 /var/cache/apt/archives/vlc_3.0_amd64.deb\n")
        self.assertEqual(r.returncode, 0)
        self.assertEqual(calls, "")

    def test_driver_nvidia_cria(self):
        _, calls = self.run_snap("nvidia-driver - - < 550 /var/cache/apt/archives/nvidia-driver_550_amd64.deb\n")
        self.assertIn("--create", calls)

    def test_sem_timeshift_configurado_nao_cria(self):
        os.remove(self.conf)
        r, calls = self.run_snap(self.KERNEL)
        self.assertEqual((r.returncode, calls), (0, ""))

    def test_sessao_live_nao_cria(self):
        with open(self.cmdline, "w") as f:
            f.write("boot=live quiet\n")
        _, calls = self.run_snap(self.KERNEL)
        self.assertEqual(calls, "")

    def test_nao_repete_em_menos_de_6h(self):
        open(self.stamp, "w").close()
        _, calls = self.run_snap(self.KERNEL)
        self.assertEqual(calls, "")
        old = time.time() - 7 * 3600
        os.utime(self.stamp, (old, old))
        _, calls = self.run_snap(self.KERNEL)
        self.assertIn("--create", calls)

    def test_pouco_espaco_nao_cria(self):
        _, calls = self.run_snap(self.KERNEL, CISMA_SNAP_FREE_KB="1000")
        self.assertEqual(calls, "")

    def test_falha_do_timeshift_nunca_trava_o_apt(self):
        fake_bin(self.d, "timeshift", "exit 1")
        r, _ = self.run_snap(self.KERNEL)
        self.assertEqual(r.returncode, 0)
        self.assertFalse(os.path.exists(self.stamp))


class RepairHelperTests(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.TemporaryDirectory()
        self.d = self.t.name
        self.apt = os.path.join(self.d, "apt")
        os.makedirs(os.path.join(self.apt, "sources.list.d"))
        fake_bin(self.d, "apt-get", 'echo "apt-get $@" >> "%s/apt.log"' % self.d)
        self.cmdline = os.path.join(self.d, "cmdline")
        with open(self.cmdline, "w") as f:
            f.write("quiet\n")

    def tearDown(self):
        self.t.cleanup()

    def run_helper(self, *args):
        env = {"PATH": self.d + ":/usr/bin:/bin", "CISMA_APT_DIR": self.apt, "CISMA_CODENAME": "trixie",
               "CISMA_REPAIR_CMDLINE": self.cmdline}
        return subprocess.run(["bash", REPAIR, *args], capture_output=True, text=True, env=env, timeout=30)

    def files(self):
        out = {}
        for f in glob.glob(os.path.join(self.apt, "sources.list.d", "*")):
            out[os.path.basename(f)] = open(f).read()
        return out

    def test_operacao_desconhecida_e_recusada(self):
        r = self.run_helper("rm-rf")
        self.assertEqual(r.returncode, 2)

    def test_sessao_live_e_recusada(self):
        with open(self.cmdline, "w") as f:
            f.write("boot=live\n")
        self.assertEqual(self.run_helper("fix-packages").returncode, 3)

    def test_fontes_vazias_ganham_debian_seguranca_e_firmware(self):
        r = self.run_helper("fix-sources")
        self.assertEqual(r.returncode, 0, r.stderr)
        files = self.files()
        joined = "\n".join(files.values())
        self.assertIn("trixie-security", joined)
        self.assertIn("non-free-firmware", joined)
        self.assertRegex(joined, r"deb http://deb\.debian\.org/debian trixie main")
        self.assertIn("apt-get update", open(os.path.join(self.d, "apt.log")).read())

    def test_fontes_corretas_nao_sao_tocadas(self):
        with open(os.path.join(self.apt, "sources.list"), "w") as f:
            f.write("deb http://deb.debian.org/debian trixie main contrib non-free non-free-firmware\n"
                    "deb http://deb.debian.org/debian trixie-updates main\n"
                    "deb http://security.debian.org/debian-security trixie-security main\n")
        self.assertEqual(self.run_helper("fix-sources").returncode, 0)
        self.assertEqual(self.files(), {})

    def test_comentario_nao_conta_como_fonte(self):
        with open(os.path.join(self.apt, "sources.list"), "w") as f:
            f.write("# deb http://deb.debian.org/debian trixie main non-free-firmware\n")
        self.assertEqual(self.run_helper("fix-sources").returncode, 0)
        self.assertIn("cisma-debian.list", self.files())

    def test_so_adiciona_o_que_falta(self):
        with open(os.path.join(self.apt, "sources.list"), "w") as f:
            f.write("deb http://deb.debian.org/debian trixie main contrib non-free non-free-firmware\n")
        self.run_helper("fix-sources")
        self.assertEqual(sorted(self.files()), ["cisma-security.list"])


class AptHelperFlatpakTests(unittest.TestCase):
    def run_helper(self, *args):
        # PATH sem flatpak: um ID valido chega na checagem do Flatpak; um invalido para antes, na validacao
        return subprocess.run([BASH, APT, *args], capture_output=True, text=True,
                              env={"PATH": "/nonexistent"}, timeout=30)

    def test_ids_invalidos(self):
        for bad in ["foo", "../etc/passwd", "a b.c", "org.x;rm -rf /", "-org.x", "org..x y", "$(id).x"]:
            for op in ("flatpak-install", "flatpak-remove"):
                r = self.run_helper(op, bad)
                self.assertEqual(r.returncode, 2, (op, bad))
                self.assertIn("invalido", r.stderr, (op, bad))

    def test_id_valido_passa_da_validacao(self):
        r = self.run_helper("flatpak-install", "org.mozilla.firefox")
        self.assertEqual(r.returncode, 2)
        self.assertIn("Flatpak nao esta instalado", r.stderr)

    def test_precisa_de_exatamente_um_id(self):
        self.assertEqual(self.run_helper("flatpak-install").returncode, 2)
        self.assertEqual(self.run_helper("flatpak-install", "a.b", "c.d").returncode, 2)


class StoreFlatpakTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.src = open(STORE, encoding="utf-8").read()
        cls.tree = ast.parse(cls.src)

    def catalog(self):
        for n in self.tree.body:
            if isinstance(n, ast.Assign) and getattr(n.targets[0], "id", "") == "CATALOG":
                return ast.literal_eval(n.value)
        self.fail("CATALOG nao encontrado")

    def func(self, name, fake_out):
        node = next(n for n in self.tree.body if isinstance(n, ast.FunctionDef) and n.name == name)

        class R:
            stdout = fake_out

        class Sub:
            SubprocessError = Exception

            @staticmethod
            def run(*a, **k):
                return R()
        ns = {"subprocess": Sub}
        exec(ast.get_source_segment(self.src, node), ns)  # noqa: S102 - so as funcoes puras do proprio repo
        return ns[name]

    def test_ids_do_flathub_do_catalogo_passam_na_validacao_do_helper(self):
        rx = re.compile(r"^[A-Za-z0-9_]+(\.[A-Za-z0-9_-]+)+$")
        fp = [c for c in self.catalog() if c[4].get("flatpak")]
        self.assertGreaterEqual(len(fp), 4)
        for name, _d, _c, pkgs, _e in fp:
            self.assertEqual(len(pkgs), 1, name)
            self.assertRegex(pkgs[0], rx)

    def test_catalogo_tem_o_basico_para_quem_vem_do_windows(self):
        ids = {p for c in self.catalog() for p in c[3]}
        for want in ("org.onlyoffice.desktopeditors", "com.usebottles.bottles", "com.github.tchx84.Flatseal",
                     "org.mozilla.firefox", "timeshift", "libreoffice"):
            self.assertIn(want, ids)

    def test_busca_do_flathub(self):
        out = ("org.gimp.GIMP\tGIMP\tEditor de imagens\n"
               "Nenhuma correspondencia encontrada\n"
               "org.inkscape.Inkscape\tInkscape\t\n")
        res = self.func("flatpak_search", out)("g")
        self.assertEqual([r[0] for r in res], ["org.gimp.GIMP", "org.inkscape.Inkscape"])
        self.assertEqual(res[0][2], "Editor de imagens")

    def test_lista_de_instalados(self):
        res = self.func("flatpak_installed", "org.gimp.GIMP\ncom.usebottles.bottles\n\n")()
        self.assertEqual(res, {"org.gimp.GIMP", "com.usebottles.bottles"})


class ShellProfileTests(unittest.TestCase):
    def sh(self, script, path="/usr/bin:/bin"):
        return subprocess.run(["bash", "--norc", "--noprofile", "-i", "-c", ". %s\n%s" % (PROFILE, script)],
                              capture_output=True, text=True, env={"PATH": path, "HOME": "/tmp"}, timeout=20)

    def test_sbin_entra_no_path_uma_vez(self):
        r = self.sh('. %s; echo "$PATH"' % PROFILE)
        parts = r.stdout.strip().split(":")
        self.assertIn("/usr/sbin", parts)
        self.assertIn("/sbin", parts)
        self.assertEqual(parts.count("/usr/sbin"), 1)
        self.assertEqual(parts[0:2], ["/usr/bin", "/bin"])        # no fim: nao muda quem tem prioridade

    def test_comando_inexistente_explica_o_que_fazer(self):
        r = self.sh("comando-que-nao-existe-xyz")
        self.assertEqual(r.returncode, 127)
        self.assertIn("apt search", r.stderr)
        self.assertIn("cisma-store", r.stderr)

    def test_comando_de_administrador_sugere_sudo(self):
        sbin = [f for f in glob.glob("/usr/sbin/*") if os.access(f, os.X_OK)]
        if not sbin:
            self.skipTest("sem /usr/sbin nesta maquina")
        name = os.path.basename(sbin[0])
        r = self.sh("command_not_found_handle %s" % name)
        self.assertEqual(r.returncode, 127)
        self.assertIn("sudo " + name, r.stderr)

    def test_sh_puro_nao_quebra(self):
        r = subprocess.run(["sh", "-c", ". %s; echo ok" % PROFILE], capture_output=True, text=True,
                           env={"PATH": "/usr/bin:/bin"}, timeout=20)
        self.assertEqual(r.stdout.strip(), "ok")


class CalamaresPostinstTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        src = open(POSTINST, encoding="utf-8").read()
        m = re.search(r"(    # Calamares: sem a pegadinha.*?)(?=    # Bluetooth: padroes)", src, re.S)
        assert m, "bloco do users.conf nao encontrado no postinst"
        cls.block = m.group(1)

    def run_block(self, text):
        with tempfile.TemporaryDirectory() as d:
            cu = os.path.join(d, "users.conf")
            open(cu, "w").write(text)
            r = subprocess.run(["sh", "-c", 'CU="%s"\n%s' % (cu, self.block)], capture_output=True, text=True, timeout=20)
            self.assertEqual(r.returncode, 0, r.stderr)
            return open(cu).read()

    def test_debian_padrao_vira_sem_senha_de_root_com_sudo(self):
        out = self.run_block("---\ndefaultGroups:\n    - users\n    - lp\nsetRootPassword: true\nsudoersGroup: wheel\n")
        self.assertIn("setRootPassword: false", out)
        self.assertIn("sudoersGroup: sudo", out)
        self.assertRegex(out, r"defaultGroups:\n\s+- sudo\n")

    def test_chaves_ausentes_sao_acrescentadas(self):
        out = self.run_block("---\ndefaultGroups:\n    - users\n")
        self.assertIn("setRootPassword: false", out)
        self.assertIn("sudoersGroup: sudo", out)

    def test_idempotente_e_sem_sudo_duplicado(self):
        once = self.run_block("---\ndefaultGroups:\n    - users\nsetRootPassword: true\n")
        twice = self.run_block(once)
        self.assertEqual(once, twice)
        self.assertEqual(len(re.findall(r"^\s+- sudo$", twice, re.M)), 1)
        self.assertEqual(twice.count("setRootPassword"), 1)


class PromessasTests(unittest.TestCase):
    """O README promete sem telemetria e sem atrito: a lista de pacotes não pode trazer o contrário."""

    def packages(self):
        pk = set()
        for f in glob.glob(os.path.join(LISTS, "*.chroot")):
            for ln in open(f, encoding="utf-8"):
                ln = ln.split("#")[0].strip()
                if ln:
                    pk.add(ln)
        return pk

    def test_sem_snap_propaganda_ou_telemetria(self):
        bad = {"snapd", "ubuntu-advantage-tools", "ubuntu-pro-client", "popularity-contest", "apport", "whoopsie",
               "ubuntu-report", "gnome-software-plugin-snap"}
        self.assertEqual(self.packages() & bad, set())

    def test_recursos_para_iniciantes_estao_na_imagem(self):
        for p in ("flatpak", "xdg-desktop-portal-gtk", "systemd-zram-generator", "unattended-upgrades", "timeshift",
                  "ntfs-3g", "exfatprogs", "sudo"):
            self.assertIn(p, self.packages())

    def test_atualizacoes_automaticas_so_seguranca_sem_reiniciar_e_sem_nvidia(self):
        cfg = open(os.path.join(PKG, "etc", "apt", "apt.conf.d", "52cisma-unattended-upgrades")).read()
        self.assertIn('Automatic-Reboot "false"', cfg)
        self.assertIn('"nvidia-"', cfg)
        auto = open(os.path.join(PKG, "etc", "apt", "apt.conf.d", "20cisma-auto-upgrades")).read()
        self.assertIn('Unattended-Upgrade "1"', auto)
        self.assertNotIn("-updates", cfg + auto)          # nada alem do padrao (seguranca) do Debian

    def test_wifi_sem_economia_de_energia_e_zram(self):
        nm = open(os.path.join(PKG, "etc", "NetworkManager", "conf.d", "20-cisma-wifi.conf")).read()
        self.assertRegex(nm, r"wifi\.powersave\s*=\s*2")
        z = open(os.path.join(PKG, "usr", "lib", "systemd", "zram-generator.conf.d", "cisma.conf")).read()
        self.assertIn("[zram0]", z)
        self.assertIn("zstd", z)

    def test_pacote_depende_do_essencial(self):
        dep = next(l for l in open(CONTROL, encoding="utf-8") if l.startswith("Depends:"))
        for p in ("flatpak", "systemd-zram-generator", "unattended-upgrades", "xdg-desktop-portal-gtk"):
            self.assertRegex(dep, r"(^|[ ,])%s([ ,]|$)" % re.escape(p))

    def test_ganchos_do_apt_apontam_para_programas_executaveis(self):
        hook = open(os.path.join(PKG, "etc", "apt", "apt.conf.d", "05cisma-snapshot")).read()
        self.assertIn("/usr/lib/cisma-os/pre-upgrade-snapshot", hook)
        for f in (SNAP, REPAIR):
            self.assertTrue(os.stat(f).st_mode & stat.S_IXUSR, f)

    def test_reparo_so_chama_operacoes_que_o_helper_aceita(self):
        ui = open(os.path.join(PKG, "usr", "bin", "cisma-repair"), encoding="utf-8").read()
        helper = open(REPAIR, encoding="utf-8").read()
        used = set(re.findall(r"run_root (\S+)", ui))
        used |= set(re.findall(r"pkexec \"\$HELPER\" (\S+)", ui))
        used = {o for o in used if re.fullmatch(r"[a-z-]+", o)}      # ignora "$op" da definicao da funcao
        self.assertTrue(used)
        for op in used:
            self.assertRegex(helper, r"(?m)^%s\)" % re.escape(op), op)


if __name__ == "__main__":
    unittest.main()
