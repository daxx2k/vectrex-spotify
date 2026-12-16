import io
import unittest
from unittest.mock import MagicMock, patch

import deploy_av
import nowplaying_poll as poll
import pi_ssh
import setup_spotify as setup


class PlaybackTests(unittest.TestCase):
    refused = 'level=info msg="3 audio keys refused in a row, waiting 1s before the next track"'

    @patch("urllib.request.urlopen")
    def test_stop_buffering_after_three_refusals(self, request):
        request.side_effect = [io.BytesIO(b'{"buffering":true,"stopped":false}'), io.BytesIO()]
        self.assertTrue(poll.stop_if_refused(self.refused))
        request.assert_called_with("http://127.0.0.1:3678/player/stop", data=b"", timeout=4)

    @patch("urllib.request.urlopen")
    def test_do_not_stop_recovered_session(self, request):
        request.return_value = io.BytesIO(b'{"buffering":false}')
        self.assertFalse(poll.stop_if_refused(self.refused))
        self.assertEqual(request.call_count, 1)

    @patch("urllib.request.urlopen")
    def test_ignore_other_messages(self, request):
        for line in ("skipping track", self.refused.replace("3 audio", "13 audio"), "playing"):
            self.assertFalse(poll.stop_if_refused(line))
        request.assert_not_called()

    def test_audio_paths(self):
        for config in (setup.INSTALL_SH, setup.CONFIG_INTERACTIVE, setup.CONFIG_FINAL):
            self.assertIn("audio_backend: pipe", config)
            self.assertIn("audio_output_pipe: /tmp/spotify.fifo", config)
            self.assertIn("audio_output_pipe_format: s16le", config)
            self.assertIn('address: "127.0.0.1"', config)
            self.assertIn("port: 3678", config)
            self.assertNotIn("/etc/asound.conf", config)
        self.assertIn("vectrex_av /tmp/spotify.fifo", deploy_av.VECTREX_AUDIO)

    def test_remote_error_propagates(self):
        client = MagicMock()
        stdout = MagicMock()
        stdout.channel.recv_exit_status.return_value = 1
        stdout.read.return_value = b""
        client.exec_command.return_value = None, stdout, io.BytesIO(b"compile failed")
        with self.assertRaisesRegex(SystemExit, "compile failed"):
            pi_ssh.run(client, "gcc", check=True)

    @patch("deploy_av.connect")
    @patch("deploy_av.sudo_prefix", return_value="sudo -n")
    @patch("deploy_av.run", return_value="")
    def test_binary_promoted_before_restart(self, run, sudo, connect):
        with patch("builtins.print"):
            deploy_av.install_services()
        commands = "\n".join(call.args[1] for call in run.call_args_list)
        self.assertIn("/vectrex_av_new", commands)
        self.assertLess(commands.index("mv -f "), commands.index("systemctl restart"))
        self.assertNotIn("pkill", commands)
        self.assertNotIn("state.json", commands)
