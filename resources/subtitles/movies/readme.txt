Subtitles for the game's movies, one SubRip (.srt) file a movie, named after the movie:

  intro.srt                      the intro at launch
  brief11.srt ... brief51.srt    the mission briefings (the log names the one playing)
  history1.srt ... history6.srt  the history movies
  making1.srt ... making6.srt    the making-of movies
  extras1.srt, extras2.srt       the extras
  credits.srt                    the credits

A file is read each time its movie starts, so you can change it and play the movie again without restarting the game.
The log (logs\mohf.log) names each movie as it starts: "movie subtitles: intro, 12 lines from ..." or "none".

Format: blocks separated by a blank line; a number (optional), the time it shows from and to
(hours:minutes:seconds,milliseconds), then one or more lines of text. Long lines are wrapped on screen.

1
00:00:02,500 --> 00:00:06,000
First line of what is said.

2
00:00:06,200 --> 00:00:09,800
Next line.
Two lines can go in one block.

Shown while PC Options > General > Subtitles and Movie subtitles under it are both on (subtitles and
movie_subtitles in settings.toml). Both are off by default.
