# The live session's own tests: the media leg's health (types/), the wire values calls and broadcast send, pinned byte
# for byte (a publisher's relay stream id), the direct leg's decisions and control codec, and the pure session logic
# (the seat, mobility and path policy, adaptation, the planners' decisions, the leg's errors, the hop's key ring). The
# codec's pins read the live paths' messages (the same wire).
pp_comms_add_folder_tests(
  pp_live
  pp_live_test
  LINK_LIBS pp_live_transport)
