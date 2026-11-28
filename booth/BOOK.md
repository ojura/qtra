# Spomenar material for the LARICS party

The party's visual and musical references come from **Kako je LARICS postao tridesetogodišnjak**, the 2026 Spomenar written and edited by Zdenko Kovačić and published by the University of Zagreb Faculty of Electrical Engineering and Computing. The notes below are based on the book's whole extracted text: the history, the people, the projects, the events, the awards, the lists of theses and publications, the statistics, the afterword, the album and the index. The selected page previews and every original photo in the party's catalog were also inspected by eye.

The book's tone is affectionate, specific and playful. Stjepan Bogdan's foreword treats the lab as a community of people who experiment, build, cook, sail, play and make music together. Base the short jokes on the book's real stories. Keep the DJ's invented lines separate from the captions that describe the historical photographs.

## Edition and local assets

- Public reader: <https://cloud.larics.fer.hr/spomenar/>
- Publisher configuration: <https://cloud.larics.fer.hr/spomenar/config.json>
- Edition observed on 17 November 2026: `publicationGeneration: 10`.
- Publisher's source SHA: `527ad3c17f4e8ab55a81a3915a6b40f4dc5b70674ccf17ab8ff7af8faf3f84b4`.
- Original PDF: <https://cloud.larics.fer.hr/spomenar-versions/527ad3c17f4e8ab55a81a3915a6b40f4dc5b70674ccf17ab8ff7af8faf3f84b4/book.pdf>
- Root of the publisher's previews: <https://cloud.larics.fer.hr/spomenar/previews/527ad3c17f4e8ab55a81a3915a6b40f4dc5b70674ccf17ab8ff7af8faf3f84b4/>
- Catalog: `/home/juraj/.local/state/larics-dj/book/cards.json`.
- Image directory: `/home/juraj/.local/state/larics-dj/book/`.
- Local copy of the compact sources: `/home/juraj/.local/state/larics-dj/book/source/`, with `layout.pdf`, `book.txt`, `manifest.json` and `reading.json`.

This edition's PDF has 460 physical pages. For the pages with Arabic page numbers, **physical PDF page = printed page + 11**. The viewer takes the physical number in `#page=`. For example, printed page 20 is <https://cloud.larics.fer.hr/spomenar/#page=31>. The front matter, numbered in Roman numerals, does not follow this formula. The viewer repository documents the same convention in `docs/spomenar.md`, and its standalone configuration for page links implements it.

The material here does not need the complete 1.61 GB original PDF. The publisher's 2.9 MB structural layout PDF contains all of the text, the publisher's page previews show each printed page in full, and `reading.json` lists the original image resources. The structural PDF is `reading/layout-7c91cdb902fcc9c56efbd012ecb73d05947784d84c754636819a5d7c0edbc2a9.pdf` under the root of the previews. The publisher's two indexes, `manifest.json` and `reading.json`, record where each image is placed on its page and which resource it comes from, so more images can be selected later.

The party's selection has **78 images: 34 original photos and 44 complete page previews**, 46,064,255 bytes in total. For the small card on the stage, prefer the entries with `kind: "photo"`. A full page preview works better when a guest opens the source, or when the typography of a page is itself the subject, as with LARICS/LYRICS.

Each catalog entry contains `filename`, `imagePath`, `path`, `kind`, `title`, `caption`, the printed `page`, `pdfPage`, `sourceUrl`, `origin` (the exact URL of the publisher's asset), `attribution`, `width`, `height` and `bytes`. Photo entries also contain the publisher's `resourceId`. The stage uses `imagePath`, `title` and `page`. The guest page loads the image from the service (`imageUrl`, a path under `/book/`) and shows it with its `title`, `caption` and `page`, with a link to its `sourceUrl`. The service reads the catalog again at every turn of the rotation, so after you add reviewed entries, replace `cards.json` atomically.

### Credits

The imprint credits the archives of LARICS, FER, ZARI and Foto sekcija KSET-a, and also Zdenko Kovačić, Stjepan Bogdan and Krešimir Petrinec. Domagoj Bogdan designed the cover. Elena Wachtler, Josip Spudić and Juraj Oršulić revised the text as editors. The photographs of the 2019 concert at KSET on printed pages 305 to 308, and the photographs of the 2022 concert on page 315, explicitly credit **Foto sekcija KSET-a**, and the catalog entries for them include that credit. When you show the original photographs, keep the credits printed in them visible.

## Music and stage cues

The first two columns below describe the book. The last column proposes new party material.

| Printed page and source | In the book | Suggested DJ use |
| --- | --- | --- |
| [20](https://cloud.larics.fer.hr/spomenar/#page=31) | Damjan Miklić and Zdenko Kovačić join Israeli colleagues for karaoke in Çeşme. The photograph includes a robot on stage. | Bring back the karaoke photo during a familiar singalong. The date stamp on the photograph and the year in the story differ, so its short caption gives the place without a year. |
| [34](https://cloud.larics.fer.hr/spomenar/#page=45) | Searches for LARICS used to suggest “Did you mean LYRICS?” The lab adopted its orange identity in 2014. | The joke about the request search comes from the lab's own history. Orange is the lab's real colour, so it works as the night's visual identity. |
| [83](https://cloud.larics.fer.hr/spomenar/#page=94) | The 2012 sailing album includes guitar playing on Šunj beach, Lopud, alongside its joking “Horror Grill” sequence. | Play an acoustic or coastal interlude, and show the guitar photo. |
| [89](https://cloud.larics.fer.hr/spomenar/#page=100) | A 2016 sailing picture is captioned as a trio of troubadours. | Stage a chorus of three characters, or a visual entrance in three beats. |
| [295](https://cloud.larics.fer.hr/spomenar/#page=306) | At HAZU's Noć muzeja in 2017, visitors ignored NAO reading the programme. The team switched to reciting the refrain of Azra's **Lijepe žene prolaze kroz grad**; Mirko Kokot joined in. | The story fits a DJ who adapts to the room. Show the Azra photo when that song is requested or played. |
| [296](https://cloud.larics.fer.hr/spomenar/#page=307) | Students and NAO performed a scene from Čapek's **R.U.R.** at Noć knjige; NAO also read Hamlet's “Biti ili ne biti” monologue. In 2023 Pepper read Arthur C. Clarke, hosted a quiz and closed with Asimov's laws. | qtra's sassy soliloquy (`snippets/soliloquy_intermission.cpp`) has a real model in the lab: NAO read Hamlet's monologue. A short caption, “Biti ili ne biti u redu čekanja”, can go with a change in the queue. |
| [300](https://cloud.larics.fer.hr/spomenar/#page=311) | Baxter served sweets as a robot Santa at the 2018 charity Advent event. | A robot can deliver the next track as a gift, and the photo shows the story behind the animation. |
| [301 to 308](https://cloud.larics.fer.hr/spomenar/#page=312) | **ROBOBAND** combined LARICS musicians with robots for a charity concert at KSET on 15 December 2019. | Use the real concert photography for the lively middle of the set. |
| [302](https://cloud.larics.fer.hr/spomenar/#page=313) | The roster includes Stjepan on vocals/guitar, Ivo and Frano on guitars, Bruno on tamburica, Robert and Matko on accordions, Alan on keyboards and Jakov Bogdan on drums. Matko coordinated human and robot musicians. | When a guitar, accordion or drum break comes, refer back to the member who played that instrument. |
| [307](https://cloud.larics.fer.hr/spomenar/#page=318) | Robert Milijaš led the audience in **Beži cujzek, beži**. Barbara Arbanas Ferreira is also pictured performing. | The book records this singalong, with its own photograph of the audience. |
| [308](https://cloud.larics.fer.hr/spomenar/#page=319) | ROBOBAND had a robot drummer. | Show the real robot during a strong drum section; an animated robot keeping time is based on it. |
| [310](https://cloud.larics.fer.hr/spomenar/#page=321) | ROBOWEEK visitors met a robot xylophonist visiting from the USA. | Particles that strike like mallets, or a short xylophone visual, can lead into this photo. |
| [311](https://cloud.larics.fer.hr/spomenar/#page=322) | The ROBOBREAK photographs include Juraj playing the event's computer game in a Santa hat. | Use it as a light personal reference when the request queue or the visualizer changes level. |
| [314 to 315](https://cloud.larics.fer.hr/spomenar/#page=325) | The 2022 LARICS band was **Plava kada zaborava**. The Advent gig was held in KSET on 22 December 2022. | Use the real band name for an occasional short title card. |
| [316](https://cloud.larics.fer.hr/spomenar/#page=327) | Robert played with **Jolly Rogers** at a St. Patrick's party on 14 March 2026. Pepper appeared in Ionesco's **Ćelava pjevačica** at the Academy of Dramatic Art in March 2025. | Irish folk and robot theatre both have a basis in the book. The Pepper image leads well into qtra's performance scenes. |
| [428](https://cloud.larics.fer.hr/spomenar/#page=439) | The afterword compares the lab's development to Ravel's **Boléro**: a quiet beginning, more instruments joining, then a powerful finish. | Build a visual crescendo in layers, or reserve Boléro for a deliberately theatrical transition or closing passage. |

The bibliography has more links to the party: the book lists *Autonomous Robots as Actors in Robotics Theatre: Tribute to the Centenary of R.U.R.* on page 414, a project for an electronic guitar tuner on page 372, drone choreography projects on pages 365, 378 and 379, and *ASSISI: Charged Hot Bees Shakin' in the Spotlight* on page 408. These are real titles, useful for an occasional nerdier reference.

## Robots and other jokes from the book

| Source | In the book | Visual or caption direction |
| --- | --- | --- |
| [3](https://cloud.larics.fer.hr/spomenar/#page=14) | The lab's recorded birth is 23 October 1996 at 13:51, in room C-11-16. | Show a very precise birthday flash, or an old-school terminal clock. |
| [5](https://cloud.larics.fer.hr/spomenar/#page=16) | Mentor, the first lab robot, arrived on 9 June 1988, before LARICS was named. | Mentor can be the elder robot character. |
| [7 to 8](https://cloud.larics.fer.hr/spomenar/#page=18) | The earlier group used the acronym FLRCG; the book jokes about how hard it is to remember. | Show an occasional announcer card with an unpronounceable acronym. |
| [24](https://cloud.larics.fer.hr/spomenar/#page=35) | The team celebrates VIV's arrival. | Show the group photograph when a robot makes a cheerful arrival. |
| [26 to 27](https://cloud.larics.fer.hr/spomenar/#page=37) | MORUS carries an underwater robot; ASSISIbf brought robots into communities of bees and fish. | Show a carrier delivering a smaller robot, or small agents gathering around a beat. |
| [63](https://cloud.larics.fer.hr/spomenar/#page=74) | Frkalica was played in Kovačić's office on 6 June 2005; the story jokingly casts Žagar as a VAR referee. | Show board-game tokens, or run a mock VAR check on the next song. |
| [70](https://cloud.larics.fer.hr/spomenar/#page=81) | The fishing story inflates a tiny catch and invents an academic award for fish-school control. | When you borrow its exaggerated scientific language, keep it clearly a joke. |
| [75](https://cloud.larics.fer.hr/spomenar/#page=86) | The 2010 sailing trip on Rebeka includes Cugopol. | Use it as a board-game motif, not as an instruction to drink. |
| [94](https://cloud.larics.fer.hr/spomenar/#page=105) | In 2018, the menus of rival boats turn into an elaborate mock dispute over food and the thickness of the parizer. | “Red čekanja narezan na 0,7 mm” is a new joke based on the menu story in the book. |
| [170 to 174](https://cloud.larics.fer.hr/spomenar/#page=181) | Aerial research began with an X-UFO from Turbo Limach; RoboSapien was passed on after Bogdan's sons outgrew it. The lab acquired six NAOs. Hexapod-FP became a robot alkar. | Show toys turning into research robots, a spinning spincopter, a six-legged courier, or a robot aiming for an alka. |
| [178](https://cloud.larics.fer.hr/spomenar/#page=189) | DynaRobin gives a hand in a 2013 demonstration during Alan Mutka's research. | Have a robot shake hands before it delivers a track. |
| [195](https://cloud.larics.fer.hr/spomenar/#page=206) | NAO demonstrates autonomous drinking from a cup in ACROSS. | Animate a small motion of lifting a cup; the source photo has three frames and already looks like an animation strip. |
| [201](https://cloud.larics.fer.hr/spomenar/#page=212) | The subCULTron team and marine robots are photographed in Venice. | Use a gentle underwater visual interlude with this real photograph from the lab. |
| [224 to 225](https://cloud.larics.fer.hr/spomenar/#page=235) | Pepper's speech recognition worked in the lab but struggled amid the noise at Weekend Media Festival. | Tell a short joke about a robot that needs the request typed during a loud party. |
| [329 to 330](https://cloud.larics.fer.hr/spomenar/#page=340) | LARICS Gripsters took third place in the human-to-robot object handover competition at ICRA 2026, with a Kinova Gen3 and the lab's SofIA gripper. | “Gripsters: primopredaja refrena” is a new caption for the robot that delivers tracks. |
| [430](https://cloud.larics.fer.hr/spomenar/#page=441) | A Singapore travel photo plays on the transit name SMRT and its Croatian reading. | Use it for an occasional joke about a travel sign. |
| [431](https://cloud.larics.fer.hr/spomenar/#page=442) | Alan Mutka and Damjan Miklić visit Ravna Gora on 7 October 2007 in a photo story about seeking the meaning of life. They find a tiny hut with a large Ožujsko sign. | For Hajdemo u planine, use the caption “Pošli tražiti smisao života. Našli Ožujsko na fasadi.” The photograph of the hut is in the catalog. |
| [433](https://cloud.larics.fer.hr/spomenar/#page=444) | Matko, Ivica and Alan attempt “trio biciklistikus” at Matko's 2011 Fulbright farewell. | Show three characters trying to share one vehicle. |
| [435](https://cloud.larics.fer.hr/spomenar/#page=446) | Breaking the Surface 2018 includes a masked ball and a guessing game about the costumes. | Let guests guess the costumes from the collage. |
| [437](https://cloud.larics.fer.hr/spomenar/#page=448) | The album calls a sunglasses portrait LARICS's Blues Brothers. | Use it for a transition to blues or soul. |
| [439](https://cloud.larics.fer.hr/spomenar/#page=450) | The Borongaj renovation story jokes that the lab used up Zagreb's orange paint. | Let orange temporarily take over the screen. |
| [440](https://cloud.larics.fer.hr/spomenar/#page=451) | Matko made a LEGO mask for his son Luka; the book invites readers to guess who tried it on. | Show the mask as a puzzle. |
| [441](https://cloud.larics.fer.hr/spomenar/#page=452) | C-11-16 hosted a Call of Duty marathon, with a joke about the desks' remaining capacity. | Play a gaming interlude, or show a mock notice about the queue's capacity. |
| [445](https://cloud.larics.fer.hr/spomenar/#page=456) | The index entry for LARICS points readers to the whole book and the next edition in twenty years. | Close with a joke about the deadline for the next party's publication. |

This edition records these numbers: 68 people employed over the lab's history (page 423), 97 projects (424), 13 companies founded by lab members, four of them listed by name as spin-offs (425), 30 doctorates, 325 completed bachelor's degrees and 402 completed engineer's or master's degrees (349, 367, 426), and 437 publications (383 to 384, 427). Present them as the book's figures at the time of this edition, not as live counts.

## Original photo selection

All the files below are in `/home/juraj/.local/state/larics-dj/book/`. `cards.json` maps every file to the exact URL of the publisher's image and to the link of its source page.

| Filename | Printed page | Scene |
| --- | ---: | --- |
| `p0031-karaoke-photo.jpg` | 20 | Çeşme karaoke with a robot |
| `p0035-viv-team-photo.jpg` | 24 | Team celebrating VIV's arrival |
| `p0065-corfu-group-photo.jpg` | 54 | ICUAS 2026 group in Corfu |
| `p0074-frkalica-photo.jpg` | 63 | Frkalica in the office |
| `p0094-guitar-photo.jpg` | 83 | Guitar on Šunj beach, Lopud |
| `p0100-troubadours-photo.jpg` | 89 | Trio trubadura |
| `p0106-sailing-2018-photo.jpg` | 95 | Sailing in the Split archipelago |
| `p0184-nao-team-photo.jpg` | 173 | Researchers and NAOs |
| `p0185-robot-alkar-photo.jpg` | 174 | Hexapod-FP robot alkar |
| `p0189-dynarobin-photo.jpg` | 178 | DynaRobin handshake demonstration |
| `p0206-nao-drinks-photo.jpg` | 195 | NAO drinking, three frames |
| `p0212-venice-team-photo.jpg` | 201 | subCULTron team and robots |
| `p0306-nao-azra-photo.jpg` | 295 | NAO and Mirko performing Azra |
| `p0307-robot-theatre-photo.jpg` | 296 | Noć knjige theatre event |
| `p0311-baxter-sweets-photo.jpg` | 300 | Baxter serving sweets |
| `p0316-roboband-live-photo.jpg` | 305 | ROBOBAND and KSET audience |
| `p0317-frontman-photo.jpg` | 306 | Stjepan Bogdan performing |
| `p0317-ivo-guitar-photo.jpg` | 306 | Ivo Vatavuk on guitar |
| `p0318-barbara-vocals-photo.jpg` | 307 | Barbara Arbanas Ferreira singing |
| `p0318-robert-singalong-photo.jpg` | 307 | Robert Milijaš leading the audience |
| `p0319-robot-drummer-photo.jpg` | 308 | Robot drummer in KSET |
| `p0321-robot-xylophone-photo.jpg` | 310 | Robot xylophonist demonstration |
| `p0322-juraj-game-photo.jpg` | 311 | Juraj playing in a Santa hat |
| `p0326-plava-kada-photo.jpg` | 315 | Gathering at the 2022 Advent gig |
| `p0327-pepper-theatre-photo.jpg` | 316 | Pepper in Ćelava pjevačica |
| `p0442-ravna-gora-photo.jpg` | 431 | Alan and Damjan at the Ravna Gora hut |
| `p0444-bicycle-trio-photo.jpg` | 433 | Three people on one bicycle |
| `p0446-masked-ball-photo.jpg` | 435 | Breaking the Surface costumes |
| `p0447-safu-mug-photo.jpg` | 436 | I love SAFU mug |
| `p0447-gift-wrapping-photo.jpg` | 436 | Christmas gift preparations |
| `p0448-blues-brothers-photo.jpg` | 437 | LARICS's Blues Brothers |
| `p0450-orange-paint-photo.jpg` | 439 | Painting at Borongaj |
| `p0451-lego-mask-photo.jpg` | 440 | LEGO-mask guessing game |
| `p0452-call-of-duty-photo.jpg` | 441 | Gaming in C-11-16 |

## Finding more material

The source text in `source/book.txt` can be searched. Its chapters, by printed page, are: history 1 to 33; identity 34 to 52; social life 53 to 104; people 105 to 141; teaching 142 to 167; research and projects 168 to 275; outreach 276 to 291; events 292 to 317; awards 318 to 345; supervised work 346 to 382; publications 383 to 422; statistics 423 to 427; afterword 428; album 429 to 442; index 443 to 447.

To add to the selection, find the physical page in `source/manifest.json`. Its `assets` give the JPEGs of the pages, and its `imageRegions` refer through `resourceId` to `source/reading.json`. Download that resource from the root of the edition's previews, check the image's content and orientation, and describe it with its printed caption. Several original image resources show more than the cropped part placed in the PDF, so the position on the page is not enough to identify the intended frame. Record the exact `origin`, the correct printed page and the attribution in the new catalog entry. An existing asset can be downloaded again directly from its entry's `origin`.
